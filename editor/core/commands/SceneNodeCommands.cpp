#include "editor/core/commands/SceneNodeCommands.h"

#include "editor/core/EditorFrameTypes.h"

#include <utility>

namespace ar::app {
namespace {

std::expected<void, core::Error>
restoreSubtreeAndSelect(CommandEnv& env, const runtime::SceneSubtreeSnapshot& snapshot) {
    auto restored = env.hierarchy.restoreSubtreeSnapshot(snapshot);
    if (!restored) {
        return std::unexpected(restored.error());
    }
    for (const auto& n : snapshot.nodes) {
        if (const auto mat = env.queries.findNodeMaterial(n.id)) {
            env.remappedMaterialIds.emplace_back(n.id, mat->materialId);
        }
    }
    env.selection = EditorSelection{restored->sceneGeneration, restored->id};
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

std::expected<void, core::Error> VisibilityEditCmd::execute(CommandEnv& env) {
    return env.nodes.setNodeVisibility(m_objectId, m_afterVisible, m_afterCastShadows);
}

std::expected<void, core::Error> VisibilityEditCmd::undo(CommandEnv& env) {
    return env.nodes.setNodeVisibility(m_objectId, m_beforeVisible, m_beforeCastShadows);
}

// ---- RenameNodeCmd ----

RenameNodeCmd::RenameNodeCmd(
    std::uint64_t sceneGeneration,
    std::uint64_t objectId,
    std::string beforeName,
    std::string afterName)
    : m_sceneGeneration(sceneGeneration), m_objectId(objectId), m_beforeName(std::move(beforeName)),
      m_afterName(std::move(afterName)) {}

std::expected<void, core::Error> RenameNodeCmd::execute(CommandEnv& env) {
    auto ok = env.nodes.renameNode(m_objectId, m_afterName);
    if (!ok) {
        return std::unexpected(ok.error());
    }
    return {};
}

std::expected<void, core::Error> RenameNodeCmd::undo(CommandEnv& env) {
    auto ok = env.nodes.renameNode(m_objectId, m_beforeName);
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

std::expected<void, core::Error> ReparentNodeCmd::execute(CommandEnv& env) {
    return env.hierarchy.setNodeParent(
        m_objectId, m_afterParentId, scene::ReparentMode::KeepLocal, m_afterLocal);
}

std::expected<void, core::Error> ReparentNodeCmd::undo(CommandEnv& env) {
    return env.hierarchy.setNodeParent(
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
LightEditCmd::applyLight(CommandEnv& env, const std::optional<scene::LocalLight>& value) {
    runtime::LightEditRequest req{};
    req.sceneGeneration = m_sceneGeneration;
    req.objectId = m_objectId;
    req.light = value;
    auto updated = env.nodes.updateNodeLight(req);
    if (!updated) {
        return std::unexpected(updated.error());
    }
    return {};
}

std::expected<void, core::Error> LightEditCmd::execute(CommandEnv& env) {
    return applyLight(env, m_after);
}

std::expected<void, core::Error> LightEditCmd::undo(CommandEnv& env) {
    return applyLight(env, m_before);
}

PreviewTransaction makeLightPreview(
    std::uint64_t sceneGeneration,
    std::uint64_t objectId,
    const scene::LocalLight& initial,
    const scene::LocalLight& latest,
    std::string key,
    std::string label) {
    const auto apply = [sceneGeneration, objectId](
                           CommandEnv& env,
                           const scene::LocalLight& value) -> std::expected<void, core::Error> {
        const auto cur = env.queries.findSceneNode(objectId);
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
        auto updated = env.nodes.updateNodeLight(req);
        if (!updated) {
            return std::unexpected(updated.error());
        }
        return {};
    };
    PreviewTransaction tx{};
    tx.key = std::move(key);
    tx.sceneGeneration = sceneGeneration;
    tx.applyLatest = [apply, latest](CommandEnv& env) { return apply(env, latest); };
    tx.revertToInitial = [apply, initial](CommandEnv& env) { return apply(env, initial); };
    tx.buildCommitCommand = [sceneGeneration, objectId, initial, latest, label = std::move(label)] {
        return std::make_unique<LightEditCmd>(sceneGeneration, objectId, initial, latest, label);
    };
    return tx;
}

namespace {
enum class NodeAction { Spawn, SpawnLight, Rename, Duplicate, Delete, Reparent };

// Each command owns its recovery state before publishing. Redo reuses the saved node IDs.
class DeferredNodeCommand final : public IEditorCommand {
public:
    DeferredNodeCommand(std::uint64_t generation, NodeAction action, std::uint64_t id = 0)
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
        case NodeAction::Spawn:
            return "Spawn Mesh";
        case NodeAction::SpawnLight:
            return light.kind == scene::LocalLightKind::Spot ? "Spawn Spot Light"
                                                             : "Spawn Point Light";
        case NodeAction::Rename:
            return "Rename Node";
        case NodeAction::Duplicate:
            return "Duplicate Node";
        case NodeAction::Delete:
            return "Delete Node";
        case NodeAction::Reparent:
            return "Reparent Node";
        }
        return "Edit Node";
    }
    std::expected<CommandProgress, core::Error> advance(CommandEnv& env) override {
        if (m_action != NodeAction::Spawn || m_initialized) {
            return IEditorCommand::advance(env);
        }
        auto ready = env.hierarchy.pollMeshSpawn(m_ticket, asset, name, transform, &m_snapshot);
        if (!ready) {
            return std::unexpected(std::move(ready.error()));
        }
        if (!ready->has_value()) {
            return CommandProgress::Pending;
        }
        m_id = (**ready).id;
        m_initialized = true;
        env.selection = {m_generation, m_id};
        return CommandProgress::Committed;
    }
    void cancelPending(CommandEnv& env) override {
        if (m_ticket != 0u) {
            env.hierarchy.cancelMeshSpawn(m_ticket);
            m_ticket = 0u;
        }
    }
    std::expected<void, core::Error> execute(CommandEnv& env) override {
        if (m_action == NodeAction::Spawn || m_action == NodeAction::SpawnLight ||
            m_action == NodeAction::Duplicate) {
            if (m_initialized) {
                return restoreSubtreeAndSelect(env, m_snapshot);
            }
            if (m_action == NodeAction::Spawn) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidState,
                        core::ErrorStage::Validation,
                        "mesh creation requires the deferred queue"});
            }
            auto result =
                m_action == NodeAction::SpawnLight
                    ? env.hierarchy.spawnLightNode(light, name, transform, parent, &m_snapshot)
                    : env.hierarchy.duplicateNode(m_id, &m_snapshot);
            if (!result) {
                return std::unexpected(result.error());
            }
            m_id = result->id;
            m_initialized = true;
            env.selection = {m_generation, m_id};
            return {};
        }
        if (!m_initialized) {
            const auto before = env.queries.findSceneNode(m_id);
            if (!before) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Validation,
                        "scene command target no longer exists"});
            }
            m_before = *before;
            if (m_action == NodeAction::Delete) {
                auto snapshot = env.queries.captureSubtreeSnapshot(m_id);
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
        if (m_action == NodeAction::Delete) {
            if (auto removed = env.hierarchy.removeNode(m_id); !removed) {
                return removed;
            }
            for (const auto& node : m_snapshot.nodes) {
                if (env.selection.objectId == node.id) {
                    env.selection = {};
                    break;
                }
            }
        } else if (m_action == NodeAction::Rename) {
            if (auto renamed = env.nodes.renameNode(m_id, name); !renamed) {
                return std::unexpected(renamed.error());
            }
        } else {
            auto result = env.hierarchy.setNodeParent(
                m_id,
                parent,
                m_initialized ? scene::ReparentMode::KeepLocal : scene::ReparentMode::KeepWorld,
                m_initialized ? std::optional<scene::Transform>(transform) : std::nullopt);
            if (!result) {
                return result;
            }
            if (!m_initialized) {
                const auto after = env.queries.findSceneNode(m_id);
                transform = {after->position, after->rotation, after->scale};
            }
        }
        m_initialized = true;
        return {};
    }
    std::expected<void, core::Error> undo(CommandEnv& env) override {
        if (m_action == NodeAction::Spawn || m_action == NodeAction::SpawnLight ||
            m_action == NodeAction::Duplicate) {
            if (auto removed = env.hierarchy.removeNode(m_id); !removed) {
                return removed;
            }
            for (const auto& node : m_snapshot.nodes) {
                if (env.selection.objectId == node.id) {
                    env.selection = {};
                    break;
                }
            }
            return {};
        }
        if (m_action == NodeAction::Delete) {
            return restoreSubtreeAndSelect(env, m_snapshot);
        }
        if (m_action == NodeAction::Rename) {
            auto renamed = env.nodes.renameNode(m_id, m_before.name);
            if (!renamed) {
                return std::unexpected(renamed.error());
            }
            return {};
        }
        return env.hierarchy.setNodeParent(
            m_id,
            m_before.parentId,
            scene::ReparentMode::KeepLocal,
            scene::Transform{m_before.position, m_before.rotation, m_before.scale});
    }

private:
    std::uint64_t m_generation;
    NodeAction m_action;
    std::uint64_t m_ticket = 0u;
    std::uint64_t m_id;
    bool m_initialized = false;
    runtime::SceneNodeDetails m_before{};
    runtime::SceneSubtreeSnapshot m_snapshot{};
};
} // namespace

void enqueueSceneNodeActions(
    CommandService& commands, std::uint64_t generation, const EditorFrameActions& actions) {
    if (actions.requestedSpawnMesh || actions.requestedSpawnLight || actions.requestedNodeRename ||
        actions.requestedDuplicateNode || actions.requestedDeleteNode ||
        actions.requestedNodeReparent) {
        commands.requestCommitPreview();
    }

    if (actions.requestedSpawnMesh) {
        auto cmd = std::make_unique<DeferredNodeCommand>(generation, NodeAction::Spawn);
        cmd->asset = actions.requestedSpawnMesh->assetRef;
        cmd->name = actions.requestedSpawnMesh->name;
        cmd->transform = actions.requestedSpawnMesh->localTransform;
        commands.enqueue(std::move(cmd));
    }
    if (actions.requestedSpawnLight) {
        auto cmd = std::make_unique<DeferredNodeCommand>(generation, NodeAction::SpawnLight);
        cmd->light = actions.requestedSpawnLight->light;
        cmd->name = actions.requestedSpawnLight->name;
        cmd->transform = actions.requestedSpawnLight->localTransform;
        cmd->parent = actions.requestedSpawnLight->parentId;
        commands.enqueue(std::move(cmd));
    }
    if (actions.requestedNodeRename) {
        auto cmd = std::make_unique<DeferredNodeCommand>(
            generation, NodeAction::Rename, actions.requestedNodeRename->objectId);
        cmd->name = actions.requestedNodeRename->name;
        commands.enqueue(std::move(cmd));
    }
    if (actions.requestedDuplicateNode) {
        commands.enqueue(
            std::make_unique<DeferredNodeCommand>(
                generation, NodeAction::Duplicate, *actions.requestedDuplicateNode));
    }
    if (actions.requestedDeleteNode) {
        commands.enqueue(
            std::make_unique<DeferredNodeCommand>(
                generation, NodeAction::Delete, *actions.requestedDeleteNode));
    }
    if (actions.requestedNodeReparent) {
        auto cmd = std::make_unique<DeferredNodeCommand>(
            generation, NodeAction::Reparent, actions.requestedNodeReparent->objectId);
        cmd->parent = actions.requestedNodeReparent->newParentId;
        commands.enqueue(std::move(cmd));
    }
}

} // namespace ar::app
