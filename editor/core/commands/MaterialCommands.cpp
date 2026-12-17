#include "editor/core/commands/MaterialCommands.h"

#include <utility>

namespace ar::app {

MaterialEditCmd::MaterialEditCmd(
    std::uint64_t sceneGeneration,
    std::uint64_t objectId,
    std::uint32_t materialId,
    runtime::MaterialEditScope scope,
    runtime::MaterialParameters before,
    runtime::MaterialParameters after,
    std::string label,
    bool wasInstanceOverride)
    : m_sceneGeneration(sceneGeneration), m_objectId(objectId), m_materialId(materialId),
      m_scope(scope), m_before(before), m_after(after), m_label(std::move(label)),
      m_wasInstanceOverride(wasInstanceOverride) {}

std::expected<void, core::Error> MaterialEditCmd::applyParams(
    const ISceneQueries& queries,
    IMaterialEdits& edits,
    const runtime::MaterialParameters& params,
    runtime::MaterialEditScope scope) {
    const auto current = queries.findNodeMaterial(m_objectId);
    if (!current) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "target node material is no longer present",
                std::nullopt});
    }
    runtime::MaterialEditRequest req{};
    req.sceneGeneration = m_sceneGeneration;
    req.objectId = m_objectId;
    req.expectedMaterialId = current->materialId;
    req.scope = scope;
    req.parameters = params;
    auto edited = edits.updateNodeMaterial(req);
    if (!edited) {
        return std::unexpected(edited.error());
    }
    m_materialId = edited->materialId;
    return {};
}

std::expected<void, core::Error> MaterialEditCmd::execute(CommandEnv& env) {
    return applyParams(env.queries, env.materials, m_after, m_scope);
}

std::expected<void, core::Error> MaterialEditCmd::undo(CommandEnv& env) {
    if (m_scope == runtime::MaterialEditScope::RestoreShared) {
        return applyParams(
            env.queries, env.materials, m_before, runtime::MaterialEditScope::InstanceOverride);
    }
    return applyParams(
        env.queries,
        env.materials,
        m_before,
        m_scope == runtime::MaterialEditScope::InstanceOverride && !m_wasInstanceOverride
            ? runtime::MaterialEditScope::RestoreShared
            : m_scope);
}

void MaterialEditCmd::onMaterialIdsRemapped(
    std::span<const std::pair<std::uint64_t, std::uint32_t>> remapped) noexcept {
    for (const auto& [objId, newMatId] : remapped) {
        if (objId == m_objectId) {
            m_materialId = newMatId;
        }
    }
}

PreviewTransaction makeMaterialPreview(
    const runtime::MaterialSnapshot& initial,
    runtime::MaterialEditScope scope,
    const runtime::MaterialParameters& latest,
    std::string key,
    std::string label) {
    const auto apply =
        [initial](
            CommandEnv& env,
            runtime::MaterialEditScope useScope,
            const runtime::MaterialParameters& parameters) -> std::expected<void, core::Error> {
        const auto current = env.queries.findNodeMaterial(initial.objectId);
        if (!current) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "preview material target is no longer present",
                    std::nullopt});
        }
        runtime::MaterialEditRequest request{};
        request.sceneGeneration = initial.sceneGeneration;
        request.objectId = initial.objectId;
        request.expectedMaterialId = current->materialId;
        request.scope = useScope;
        request.parameters = parameters;
        auto changed = env.materials.updateNodeMaterial(request);
        if (!changed) {
            return std::unexpected(changed.error());
        }
        return {};
    };
    PreviewTransaction tx{};
    tx.key = std::move(key);
    tx.sceneGeneration = initial.sceneGeneration;
    tx.applyLatest = [apply, scope, latest](CommandEnv& env) { return apply(env, scope, latest); };
    tx.revertToInitial = [apply, scope, initial](CommandEnv& env) {
        const auto restore =
            scope == runtime::MaterialEditScope::InstanceOverride && !initial.isInstanceOverride
                ? runtime::MaterialEditScope::RestoreShared
                : scope;
        return apply(env, restore, initial.parameters);
    };
    tx.buildCommitCommand = [initial, scope, latest, label = std::move(label)] {
        return std::make_unique<MaterialEditCmd>(
            initial.sceneGeneration,
            initial.objectId,
            initial.materialId,
            scope,
            initial.parameters,
            latest,
            label,
            initial.isInstanceOverride);
    };
    return tx;
}

} // namespace ar::app
