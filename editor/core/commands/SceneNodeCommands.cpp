#include "editor/core/commands/SceneNodeCommands.h"

#include "editor/core/EditorFrameTypes.h"

#include <utility>

namespace ar::app {
namespace {

std::expected<void, core::Error>
restoreSubtreeAndSelect(HierarchyCommandView view, const runtime::SceneSubtreeSnapshot& snapshot) {
    auto restored = view.hierarchy.restoreSubtreeSnapshot(snapshot);
    if (!restored) {
        return std::unexpected(restored.error());
    }
    for (const auto& n : snapshot.nodes) {
        if (const auto mat = view.queries.findNodeMaterial(n.id)) {
            view.remappedMaterialIds.emplace_back(n.id, mat->materialId);
        }
    }
    view.selection = EditorSelection{restored->sceneGeneration, restored->id};
    return {};
}

} // namespace

// ---- VisibilityEditCmd ----

VisibilityEditCmd::VisibilityEditCmd(
    std::uint64_t sceneGeneration,
    std::uint64_t objectId,
    bool beforeVisible,
    bool beforeCastShadows,
    bool afterVisible,
    bool afterCastShadows)
    : m_sceneGeneration(sceneGeneration), m_objectId(objectId), m_beforeVisible(beforeVisible),
      m_beforeCastShadows(beforeCastShadows), m_afterVisible(afterVisible),
      m_afterCastShadows(afterCastShadows) {}

std::expected<void, core::Error> VisibilityEditCmd::executeNode(NodeCommandView view) {
    return view.nodes.setNodeVisibility(m_objectId, m_afterVisible, m_afterCastShadows);
}

std::expected<void, core::Error> VisibilityEditCmd::undoNode(NodeCommandView view) {
    return view.nodes.setNodeVisibility(m_objectId, m_beforeVisible, m_beforeCastShadows);
}

// ---- RenameNodeCmd ----

RenameNodeCmd::RenameNodeCmd(
    std::uint64_t sceneGeneration,
    std::uint64_t objectId,
    std::string beforeName,
    std::string afterName)
    : m_sceneGeneration(sceneGeneration), m_objectId(objectId), m_beforeName(std::move(beforeName)),
      m_afterName(std::move(afterName)) {}

std::expected<void, core::Error> RenameNodeCmd::executeNode(NodeCommandView view) {
    auto ok = view.nodes.renameNode(m_objectId, m_afterName);
    if (!ok) {
        return std::unexpected(ok.error());
    }
    return {};
}

std::expected<void, core::Error> RenameNodeCmd::undoNode(NodeCommandView view) {
    auto ok = view.nodes.renameNode(m_objectId, m_beforeName);
    if (!ok) {
        return std::unexpected(ok.error());
    }
    return {};
}

// ---- ReparentNodeCmd ----

ReparentNodeCmd::ReparentNodeCmd(
    std::uint64_t sceneGeneration,
    std::uint64_t objectId,
    std::uint64_t beforeParentId,
    scene::Transform beforeLocal,
    std::uint64_t afterParentId,
    scene::Transform afterLocal)
    : m_sceneGeneration(sceneGeneration), m_objectId(objectId), m_beforeParentId(beforeParentId),
      m_beforeLocal(beforeLocal), m_afterParentId(afterParentId), m_afterLocal(afterLocal) {}

std::expected<void, core::Error> ReparentNodeCmd::executeHierarchy(HierarchyCommandView view) {
    return view.hierarchy.setNodeParent(
        m_objectId, m_afterParentId, scene::ReparentMode::KeepLocal, m_afterLocal);
}

std::expected<void, core::Error> ReparentNodeCmd::undoHierarchy(HierarchyCommandView view) {
    return view.hierarchy.setNodeParent(
        m_objectId, m_beforeParentId, scene::ReparentMode::KeepLocal, m_beforeLocal);
}

// ---- LightEditCmd ----

LightEditCmd::LightEditCmd(
    std::uint64_t sceneGeneration,
    std::uint64_t objectId,
    std::optional<scene::LocalLight> before,
    std::optional<scene::LocalLight> after,
    std::string label)
    : m_sceneGeneration(sceneGeneration), m_objectId(objectId), m_before(before), m_after(after),
      m_label(std::move(label)) {}

std::expected<void, core::Error>
LightEditCmd::applyLight(NodeCommandView view, const std::optional<scene::LocalLight>& value) {
    runtime::LightEditRequest req{};
    req.sceneGeneration = m_sceneGeneration;
    req.objectId = m_objectId;
    req.light = value;
    auto updated = view.nodes.updateNodeLight(req);
    if (!updated) {
        return std::unexpected(updated.error());
    }
    return {};
}

std::expected<void, core::Error> LightEditCmd::executeNode(NodeCommandView view) {
    return applyLight(view, m_after);
}

std::expected<void, core::Error> LightEditCmd::undoNode(NodeCommandView view) {
    return applyLight(view, m_before);
}

PreviewTransaction makeLightPreview(
    std::uint64_t sceneGeneration,
    std::uint64_t objectId,
    const scene::LocalLight& initial,
    const scene::LocalLight& latest,
    std::string key,
    std::string label) {
    const auto apply = [sceneGeneration, objectId](
                           NodeCommandView view,
                           const scene::LocalLight& value) -> std::expected<void, core::Error> {
        const auto cur = view.queries.findSceneNode(objectId);
        if (!cur) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "preview light target is no longer present",
                    std::nullopt});
        }
        runtime::LightEditRequest req{};
        req.sceneGeneration = sceneGeneration;
        req.objectId = objectId;
        req.light = value;
        auto updated = view.nodes.updateNodeLight(req);
        if (!updated) {
            return std::unexpected(updated.error());
        }
        return {};
    };
    PreviewTransaction tx{};
    tx.key = std::move(key);
    tx.sceneGeneration = sceneGeneration;
    tx.applyLatest = [apply, latest](CommandEnv& env) { return apply(env.nodeView(), latest); };
    tx.revertToInitial = [apply, initial](CommandEnv& env) {
        return apply(env.nodeView(), initial);
    };
    tx.buildCommitCommand = [sceneGeneration, objectId, initial, latest, label = std::move(label)] {
        return std::make_unique<LightEditCmd>(sceneGeneration, objectId, initial, latest, label);
    };
    return tx;
}

// ---- DirectionalLightEditCmd ----

DirectionalLightEditCmd::DirectionalLightEditCmd(
    std::uint64_t sceneGeneration,
    std::optional<render::DirectionalLight> beforeOverride,
    std::optional<render::DirectionalLight> afterOverride,
    std::string label)
    : m_sceneGeneration(sceneGeneration), m_before(beforeOverride), m_beforeCaptured(true),
      m_after(afterOverride), m_label(std::move(label)) {}

DirectionalLightEditCmd::DirectionalLightEditCmd(
    std::uint64_t sceneGeneration,
    std::optional<render::DirectionalLight> afterOverride,
    std::string label)
    : m_sceneGeneration(sceneGeneration), m_after(afterOverride), m_label(std::move(label)) {}

std::expected<void, core::Error>
DirectionalLightEditCmd::executeLighting(LightingCommandView view) {
    std::optional<render::DirectionalLight> capturedBefore = m_before;
    if (!m_beforeCaptured) {
        capturedBefore = view.queries.sceneDirectionalLightOverride();
    }
    if (auto applied = view.lighting.setDirectionalLightOverride(m_after); !applied) {
        return applied;
    }
    if (!m_beforeCaptured) {
        m_before = capturedBefore;
        m_beforeCaptured = true;
    }
    return {};
}

std::expected<void, core::Error> DirectionalLightEditCmd::undoLighting(LightingCommandView view) {
    if (!m_beforeCaptured) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "directional light command has no prior state to restore"});
    }
    return view.lighting.setDirectionalLightOverride(m_before);
}

PreviewTransaction makeDirectionalLightPreview(
    std::uint64_t sceneGeneration,
    std::optional<render::DirectionalLight> initialOverride,
    const render::DirectionalLight& latest,
    std::string key,
    std::string label) {
    PreviewTransaction tx{};
    tx.key = std::move(key);
    tx.sceneGeneration = sceneGeneration;
    tx.applyLatest = [latest](CommandEnv& env) {
        return env.lightingView().lighting.setDirectionalLightOverride(latest);
    };
    tx.revertToInitial = [initialOverride](CommandEnv& env) {
        return env.lightingView().lighting.setDirectionalLightOverride(initialOverride);
    };
    tx.buildCommitCommand = [sceneGeneration, initialOverride, latest, label = std::move(label)] {
        return std::make_unique<DirectionalLightEditCmd>(
            sceneGeneration,
            initialOverride,
            std::optional<render::DirectionalLight>(latest),
            label);
    };
    return tx;
}

namespace {

class DeferredRenameCmd final : public INodeCommand {
public:
    DeferredRenameCmd(std::uint64_t generation, std::uint64_t id, std::string afterName)
        : m_generation(generation), m_id(id), m_afterName(std::move(afterName)) {}

    std::uint64_t sceneGeneration() const noexcept override {
        return m_generation;
    }
    std::string_view label() const noexcept override {
        return "Rename Node";
    }

private:
    std::expected<void, core::Error> executeNode(NodeCommandView view) override {
        if (!m_initialized) {
            const auto before = view.queries.findSceneNode(m_id);
            if (!before) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Validation,
                        "scene command target no longer exists"});
            }
            m_beforeName = before->name;
        }
        if (auto renamed = view.nodes.renameNode(m_id, m_afterName); !renamed) {
            return std::unexpected(renamed.error());
        }
        m_initialized = true;
        return {};
    }
    std::expected<void, core::Error> undoNode(NodeCommandView view) override {
        if (auto renamed = view.nodes.renameNode(m_id, m_beforeName); !renamed) {
            return std::unexpected(renamed.error());
        }
        return {};
    }

    std::uint64_t m_generation = 0u;
    std::uint64_t m_id = 0u;
    std::string m_beforeName;
    std::string m_afterName;
    bool m_initialized = false;
};

enum class HierarchyAction { Spawn, SpawnLight, Duplicate, Delete, Reparent };

// Each hierarchy command owns its recovery state before publishing. Redo reuses saved node IDs.
class DeferredHierarchyCommand final : public IHierarchyCommand {
public:
    DeferredHierarchyCommand(std::uint64_t generation, HierarchyAction action, std::uint64_t id = 0)
        : m_generation(generation), m_action(action), m_id(id) {}
    std::filesystem::path asset;
    scene::LocalLight light{};
    std::string name;
    scene::Transform transform{};
    std::uint64_t parent = scene::kNoParent;
    std::uint64_t sceneGeneration() const noexcept override {
        return m_generation;
    }
    std::string_view label() const noexcept override {
        switch (m_action) {
        case HierarchyAction::Spawn:
            return "Spawn Mesh";
        case HierarchyAction::SpawnLight:
            return light.kind == scene::LocalLightKind::Spot ? "Spawn Spot Light"
                                                             : "Spawn Point Light";
        case HierarchyAction::Duplicate:
            return "Duplicate Node";
        case HierarchyAction::Delete:
            return "Delete Node";
        case HierarchyAction::Reparent:
            return "Reparent Node";
        }
        return "Edit Node";
    }

private:
    std::expected<CommandProgress, core::Error>
    advanceHierarchy(HierarchyCommandView view) override {
        if (m_action != HierarchyAction::Spawn || m_initialized) {
            return IHierarchyCommand::advanceHierarchy(view);
        }
        auto ready = view.hierarchy.pollMeshSpawn(m_ticket, asset, name, transform, &m_snapshot);
        if (!ready) {
            return std::unexpected(std::move(ready.error()));
        }
        if (!ready->has_value()) {
            return CommandProgress::Pending;
        }
        m_id = (**ready).id;
        m_initialized = true;
        view.selection = {m_generation, m_id};
        return CommandProgress::Committed;
    }
    void cancelPendingHierarchy(HierarchyCommandView view) override {
        if (m_ticket != 0u) {
            view.hierarchy.cancelMeshSpawn(m_ticket);
            m_ticket = 0u;
        }
    }
    std::expected<void, core::Error> executeHierarchy(HierarchyCommandView view) override {
        if (m_action == HierarchyAction::Spawn || m_action == HierarchyAction::SpawnLight ||
            m_action == HierarchyAction::Duplicate) {
            if (m_initialized) {
                return restoreSubtreeAndSelect(view, m_snapshot);
            }
            if (m_action == HierarchyAction::Spawn) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidState,
                        core::ErrorStage::Validation,
                        "mesh creation requires the deferred queue"});
            }
            auto result =
                m_action == HierarchyAction::SpawnLight
                    ? view.hierarchy.spawnLightNode(light, name, transform, parent, &m_snapshot)
                    : view.hierarchy.duplicateNode(m_id, &m_snapshot);
            if (!result) {
                return std::unexpected(result.error());
            }
            m_id = result->id;
            m_initialized = true;
            view.selection = {m_generation, m_id};
            return {};
        }
        if (!m_initialized) {
            const auto before = view.queries.findSceneNode(m_id);
            if (!before) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Validation,
                        "scene command target no longer exists"});
            }
            m_before = *before;
            if (m_action == HierarchyAction::Delete) {
                auto snapshot = view.queries.captureSubtreeSnapshot(m_id);
                if (!snapshot) {
                    return std::unexpected(
                        core::Error{
                            core::ErrorCategory::InvalidState,
                            core::ErrorStage::Validation,
                            "cannot capture subtree before deletion"});
                }
                m_snapshot = std::move(*snapshot);
            }
        }
        if (m_action == HierarchyAction::Delete) {
            if (auto removed = view.hierarchy.removeNode(m_id); !removed) {
                return removed;
            }
            for (const auto& node : m_snapshot.nodes) {
                if (view.selection.objectId == node.id) {
                    view.selection = {};
                    break;
                }
            }
        } else {
            auto result = view.hierarchy.setNodeParent(
                m_id,
                parent,
                m_initialized ? scene::ReparentMode::KeepLocal : scene::ReparentMode::KeepWorld,
                m_initialized ? std::optional<scene::Transform>(transform) : std::nullopt);
            if (!result) {
                return result;
            }
            if (!m_initialized) {
                const auto after = view.queries.findSceneNode(m_id);
                transform = {after->position, after->rotation, after->scale};
            }
        }
        m_initialized = true;
        return {};
    }
    std::expected<void, core::Error> undoHierarchy(HierarchyCommandView view) override {
        if (m_action == HierarchyAction::Spawn || m_action == HierarchyAction::SpawnLight ||
            m_action == HierarchyAction::Duplicate) {
            if (auto removed = view.hierarchy.removeNode(m_id); !removed) {
                return removed;
            }
            for (const auto& node : m_snapshot.nodes) {
                if (view.selection.objectId == node.id) {
                    view.selection = {};
                    break;
                }
            }
            return {};
        }
        if (m_action == HierarchyAction::Delete) {
            return restoreSubtreeAndSelect(view, m_snapshot);
        }
        return view.hierarchy.setNodeParent(
            m_id,
            m_before.parentId,
            scene::ReparentMode::KeepLocal,
            scene::Transform{m_before.position, m_before.rotation, m_before.scale});
    }

    std::uint64_t m_generation;
    HierarchyAction m_action;
    std::uint64_t m_ticket = 0u;
    std::uint64_t m_id;
    bool m_initialized = false;
    runtime::SceneNodeDetails m_before{};
    runtime::SceneSubtreeSnapshot m_snapshot{};
};
} // namespace

void enqueueSceneNodeActions(
    CommandService& commands, std::uint64_t generation, const EditorFrameActions& actions) {
    if (actions.requestedLight || actions.requestedSpawnMesh || actions.requestedSpawnLight ||
        actions.requestedNodeRename || actions.requestedDuplicateNode ||
        actions.requestedDeleteNode || actions.requestedNodeReparent) {
        commands.requestCommitPreview();
    }

    if (actions.requestedLight) {
        commands.enqueue(
            std::make_unique<DirectionalLightEditCmd>(generation, *actions.requestedLight));
    }

    if (actions.requestedSpawnMesh) {
        auto cmd = std::make_unique<DeferredHierarchyCommand>(generation, HierarchyAction::Spawn);
        cmd->asset = actions.requestedSpawnMesh->assetRef;
        cmd->name = actions.requestedSpawnMesh->name;
        cmd->transform = actions.requestedSpawnMesh->localTransform;
        commands.enqueue(std::move(cmd));
    }
    if (actions.requestedSpawnLight) {
        auto cmd =
            std::make_unique<DeferredHierarchyCommand>(generation, HierarchyAction::SpawnLight);
        cmd->light = actions.requestedSpawnLight->light;
        cmd->name = actions.requestedSpawnLight->name;
        cmd->transform = actions.requestedSpawnLight->localTransform;
        cmd->parent = actions.requestedSpawnLight->parentId;
        commands.enqueue(std::move(cmd));
    }
    if (actions.requestedNodeRename) {
        commands.enqueue(
            std::make_unique<DeferredRenameCmd>(
                generation,
                actions.requestedNodeRename->objectId,
                actions.requestedNodeRename->name));
    }
    if (actions.requestedDuplicateNode) {
        commands.enqueue(
            std::make_unique<DeferredHierarchyCommand>(
                generation, HierarchyAction::Duplicate, *actions.requestedDuplicateNode));
    }
    if (actions.requestedDeleteNode) {
        commands.enqueue(
            std::make_unique<DeferredHierarchyCommand>(
                generation, HierarchyAction::Delete, *actions.requestedDeleteNode));
    }
    if (actions.requestedNodeReparent) {
        auto cmd = std::make_unique<DeferredHierarchyCommand>(
            generation, HierarchyAction::Reparent, actions.requestedNodeReparent->objectId);
        cmd->parent = actions.requestedNodeReparent->newParentId;
        commands.enqueue(std::move(cmd));
    }
}

} // namespace ar::app
