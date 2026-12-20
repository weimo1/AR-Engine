#pragma once

#include "editor/core/CommandService.h"

#include <cstdint>
#include <optional>
#include <string>

namespace ar::app {

struct EditorFrameActions;
// Converts scene-edit intents to owned commands; never mutates the backend while drawing UI.
void enqueueSceneNodeActions(
    CommandService& commands, std::uint64_t generation, const EditorFrameActions& actions);

class VisibilityEditCmd final : public INodeCommand {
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

private:
    [[nodiscard]] std::expected<void, core::Error> executeNode(NodeCommandView view) override;
    [[nodiscard]] std::expected<void, core::Error> undoNode(NodeCommandView view) override;

    std::uint64_t m_sceneGeneration = 0u;
    std::uint64_t m_objectId = 0u;
    bool m_beforeVisible = true;
    bool m_beforeCastShadows = true;
    bool m_afterVisible = true;
    bool m_afterCastShadows = true;
};

class RenameNodeCmd final : public INodeCommand {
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

private:
    [[nodiscard]] std::expected<void, core::Error> executeNode(NodeCommandView view) override;
    [[nodiscard]] std::expected<void, core::Error> undoNode(NodeCommandView view) override;

    std::uint64_t m_sceneGeneration = 0u;
    std::uint64_t m_objectId = 0u;
    std::string m_beforeName;
    std::string m_afterName;
};

class ReparentNodeCmd final : public IHierarchyCommand {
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

private:
    [[nodiscard]] std::expected<void, core::Error>
    executeHierarchy(HierarchyCommandView view) override;
    [[nodiscard]] std::expected<void, core::Error>
    undoHierarchy(HierarchyCommandView view) override;

    std::uint64_t m_sceneGeneration = 0u;
    std::uint64_t m_objectId = 0u;
    std::uint64_t m_beforeParentId = scene::kNoParent;
    scene::Transform m_beforeLocal{};
    std::uint64_t m_afterParentId = scene::kNoParent;
    scene::Transform m_afterLocal{};
};

class LightEditCmd final : public INodeCommand {
public:
    LightEditCmd(
        std::uint64_t sceneGeneration,
        std::uint64_t objectId,
        std::optional<scene::LocalLight> before,
        std::optional<scene::LocalLight> after,
        std::string label = "Edit Light");

    [[nodiscard]] std::string_view label() const noexcept override {
        return m_label;
    }
    [[nodiscard]] std::uint64_t sceneGeneration() const noexcept override {
        return m_sceneGeneration;
    }

private:
    [[nodiscard]] std::expected<void, core::Error> executeNode(NodeCommandView view) override;
    [[nodiscard]] std::expected<void, core::Error> undoNode(NodeCommandView view) override;
    [[nodiscard]] std::expected<void, core::Error>
    applyLight(NodeCommandView view, const std::optional<scene::LocalLight>& value);

    std::uint64_t m_sceneGeneration = 0u;
    std::uint64_t m_objectId = 0u;
    std::optional<scene::LocalLight> m_before;
    std::optional<scene::LocalLight> m_after;
    std::string m_label;
};

[[nodiscard]] PreviewTransaction makeLightPreview(
    std::uint64_t sceneGeneration,
    std::uint64_t objectId,
    const scene::LocalLight& initial,
    const scene::LocalLight& latest,
    std::string key,
    std::string label = "Edit Light");

class DirectionalLightEditCmd final : public ILightingCommand {
public:
    DirectionalLightEditCmd(
        std::uint64_t sceneGeneration,
        std::optional<render::DirectionalLight> beforeOverride,
        std::optional<render::DirectionalLight> afterOverride,
        std::string label = "Edit Directional Light");

    DirectionalLightEditCmd(
        std::uint64_t sceneGeneration,
        std::optional<render::DirectionalLight> afterOverride,
        std::string label = "Edit Directional Light");

    [[nodiscard]] std::string_view label() const noexcept override {
        return m_label;
    }
    [[nodiscard]] std::uint64_t sceneGeneration() const noexcept override {
        return m_sceneGeneration;
    }

private:
    [[nodiscard]] std::expected<void, core::Error>
    executeLighting(LightingCommandView view) override;
    [[nodiscard]] std::expected<void, core::Error> undoLighting(LightingCommandView view) override;

    std::uint64_t m_sceneGeneration = 0u;
    std::optional<render::DirectionalLight> m_before;
    bool m_beforeCaptured = false;
    std::optional<render::DirectionalLight> m_after;
    std::string m_label;
};

PreviewTransaction makeDirectionalLightPreview(
    std::uint64_t sceneGeneration,
    std::optional<render::DirectionalLight> initialOverride,
    const render::DirectionalLight& latest,
    std::string key,
    std::string label = "Edit Directional Light");

} // namespace ar::app
