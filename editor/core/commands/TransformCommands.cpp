#include "editor/core/commands/TransformCommands.h"

#include <utility>

namespace ar::app {

TransformEditCmd::TransformEditCmd(
    std::uint64_t sceneGeneration,
    std::uint64_t objectId,
    scene::Transform before,
    scene::Transform after,
    std::string label)
    : m_sceneGeneration(sceneGeneration), m_objectId(objectId), m_before(before), m_after(after),
      m_label(std::move(label)) {}

std::expected<void, core::Error> TransformEditCmd::applyTransform(
    const ISceneQueries& queries, INodeEdits& edits, const scene::Transform& transform) {
    const auto current = queries.findSceneNode(m_objectId);
    if (!current) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "target node is no longer present",
                std::nullopt});
    }
    runtime::TransformEditRequest req{};
    req.sceneGeneration = m_sceneGeneration;
    req.objectId = m_objectId;
    req.position = transform.position;
    req.rotation = transform.rotation;
    req.scale = transform.scale;
    auto edited = edits.updateNodeTransform(req);
    if (!edited) {
        return std::unexpected(edited.error());
    }
    return {};
}

std::expected<void, core::Error> TransformEditCmd::execute(CommandEnv& env) {
    return applyTransform(env.queries, env.nodes, m_after);
}

std::expected<void, core::Error> TransformEditCmd::undo(CommandEnv& env) {
    return applyTransform(env.queries, env.nodes, m_before);
}

} // namespace ar::app
