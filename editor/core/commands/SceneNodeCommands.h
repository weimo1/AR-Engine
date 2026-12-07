#pragma once

#include "editor/core/CommandService.h"

#include <cstdint>
#include <string>

namespace ar::app {

struct EditorFrameActions;
// Converts scene-edit intents to owned commands; never mutates the backend while drawing UI.
void enqueueSceneNodeActions(
    CommandService& commands, std::uint64_t generation, const EditorFrameActions& actions);

class VisibilityEditCmd final : public IEditorCommand {
public:
    VisibilityEditCmd(
        std::uint64_t sceneGeneration,
        std::uint64_t objectId,
        bool beforeVisible,
        bool beforeCastShadows,
        bool afterVisible,
        bool afterCastShadows);

    [[nodiscard]] std::string_view label() const noexcept override {
        return "Edit Visibility";
    }
    [[nodiscard]] std::uint64_t sceneGeneration() const noexcept override {
        return m_sceneGeneration;
    }

    [[nodiscard]] std::expected<void, core::Error> execute(CommandEnv& env) override;
    [[nodiscard]] std::expected<void, core::Error> undo(CommandEnv& env) override;

private:
    std::uint64_t m_sceneGeneration = 0u;
    std::uint64_t m_objectId = 0u;
    bool m_beforeVisible = true;
    bool m_beforeCastShadows = true;
    bool m_afterVisible = true;
    bool m_afterCastShadows = true;
};

class RenameNodeCmd final : public IEditorCommand {
public:
    RenameNodeCmd(
        std::uint64_t sceneGeneration,
        std::uint64_t objectId,
        std::string beforeName,
        std::string afterName);

    [[nodiscard]] std::string_view label() const noexcept override {
        return "Rename Node";
    }
    [[nodiscard]] std::uint64_t sceneGeneration() const noexcept override {
        return m_sceneGeneration;
    }

    [[nodiscard]] std::expected<void, core::Error> execute(CommandEnv& env) override;
    [[nodiscard]] std::expected<void, core::Error> undo(CommandEnv& env) override;

private:
    std::uint64_t m_sceneGeneration = 0u;
    std::uint64_t m_objectId = 0u;
    std::string m_beforeName;
    std::string m_afterName;
};

class ReparentNodeCmd final : public IEditorCommand {
public:
    ReparentNodeCmd(
        std::uint64_t sceneGeneration,
        std::uint64_t objectId,
        std::uint64_t beforeParentId,
        scene::Transform beforeLocal,
        std::uint64_t afterParentId,
        scene::Transform afterLocal);

    [[nodiscard]] std::string_view label() const noexcept override {
        return "Reparent Node";
    }
    [[nodiscard]] std::uint64_t sceneGeneration() const noexcept override {
        return m_sceneGeneration;
    }

    [[nodiscard]] std::expected<void, core::Error> execute(CommandEnv& env) override;
    [[nodiscard]] std::expected<void, core::Error> undo(CommandEnv& env) override;

private:
    std::uint64_t m_sceneGeneration = 0u;
    std::uint64_t m_objectId = 0u;
    std::uint64_t m_beforeParentId = scene::kNoParent;
    scene::Transform m_beforeLocal{};
    std::uint64_t m_afterParentId = scene::kNoParent;
    scene::Transform m_afterLocal{};
};

} // namespace ar::app
