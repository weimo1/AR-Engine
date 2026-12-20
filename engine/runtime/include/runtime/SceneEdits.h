#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string_view>

#include "core/Error.h"
#include "render/scene/StaticRenderInput.h"
#include "runtime/SceneOutline.h"

namespace ar::runtime {
// Borrowed capabilities for scene tools. No presentation, device or session lifecycle authority.
class ISceneQueries {
public:
    virtual ~ISceneQueries() = default;
    [[nodiscard]] virtual std::uint64_t activeSceneGeneration() const noexcept = 0;
    [[nodiscard]] virtual std::optional<render::DirectionalLight>
    activeDirectionalLight() const noexcept = 0;
    [[nodiscard]] virtual std::optional<render::DirectionalLight>
    sceneDirectionalLightOverride() const noexcept = 0;
    [[nodiscard]] virtual std::optional<SceneNodeDetails>
    findSceneNode(std::uint64_t objectId) const = 0;
    [[nodiscard]] virtual std::optional<MaterialSnapshot>
    findNodeMaterial(std::uint64_t objectId) const = 0;
    [[nodiscard]] virtual std::optional<SceneSubtreeSnapshot>
    captureSubtreeSnapshot(std::uint64_t objectId) const = 0;
};

class IMaterialEdits {
public:
    virtual ~IMaterialEdits() = default;
    [[nodiscard]] virtual std::expected<MaterialSnapshot, core::Error>
    updateNodeMaterial(const MaterialEditRequest& request) = 0;
};

class INodeEdits {
public:
    virtual ~INodeEdits() = default;
    [[nodiscard]] virtual std::expected<SceneNodeDetails, core::Error>
    updateNodeLight(const LightEditRequest& request) = 0;
    [[nodiscard]] virtual std::expected<SceneNodeDetails, core::Error>
    updateNodeTransform(const TransformEditRequest& request) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error>
    setNodeVisibility(std::uint64_t objectId, bool visible, bool castShadows) = 0;
    [[nodiscard]] virtual std::expected<SceneNodeDetails, core::Error>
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
    [[nodiscard]] virtual std::expected<std::optional<SceneNodeDetails>, core::Error> pollMeshSpawn(
        std::uint64_t& ticket,
        const std::filesystem::path& assetRef,
        std::string_view name,
        const scene::Transform& localTransform,
        SceneSubtreeSnapshot* undoSnapshot = nullptr) = 0;
    virtual void cancelMeshSpawn(std::uint64_t ticket) = 0;
    [[nodiscard]] virtual std::expected<SceneNodeDetails, core::Error> spawnLightNode(
        const scene::LocalLight& light,
        std::string_view name,
        const scene::Transform& localTransform,
        std::uint64_t parentId = scene::kNoParent,
        SceneSubtreeSnapshot* undoSnapshot = nullptr) = 0;
    [[nodiscard]] virtual std::expected<SceneNodeDetails, core::Error>
    duplicateNode(std::uint64_t objectId, SceneSubtreeSnapshot* undoSnapshot = nullptr) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error> removeNode(std::uint64_t objectId) = 0;
    [[nodiscard]] virtual std::expected<SceneNodeDetails, core::Error>
    restoreSubtreeSnapshot(const SceneSubtreeSnapshot& snapshot) = 0;
};

class ISceneLightingEdits {
public:
    virtual ~ISceneLightingEdits() = default;
    [[nodiscard]] virtual std::expected<void, core::Error>
    setDirectionalLight(const render::DirectionalLight& light) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error>
    setDirectionalLightOverride(const std::optional<render::DirectionalLight>& light) = 0;
};

class ISceneEdits : public ISceneQueries,
                    public IMaterialEdits,
                    public INodeEdits,
                    public IHierarchyEdits,
                    public ISceneLightingEdits {
public:
    ~ISceneEdits() override = default;
};

} // namespace ar::runtime
