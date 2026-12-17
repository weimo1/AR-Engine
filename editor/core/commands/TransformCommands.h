#pragma once

#include "editor/core/CommandService.h"

#include <cstdint>
#include <string>

namespace ar::app {

class TransformEditCmd final : public IEditorCommand {
public:
    TransformEditCmd(
        std::uint64_t sceneGeneration,
        std::uint64_t objectId,
        scene::Transform before,
        scene::Transform after,
        std::string label = "Edit Transform");

    [[nodiscard]] std::string_view label() const noexcept override {
        return m_label;
    }
    [[nodiscard]] std::uint64_t sceneGeneration() const noexcept override {
        return m_sceneGeneration;
    }

    [[nodiscard]] std::expected<void, core::Error> execute(CommandEnv& env) override;
    [[nodiscard]] std::expected<void, core::Error> undo(CommandEnv& env) override;

private:
    [[nodiscard]] std::expected<void, core::Error> applyTransform(
        const ISceneQueries& queries, INodeEdits& edits, const scene::Transform& transform);

    std::uint64_t m_sceneGeneration = 0u;
    std::uint64_t m_objectId = 0u;
    scene::Transform m_before{};
    scene::Transform m_after{};
    std::string m_label;
};

} // namespace ar::app
