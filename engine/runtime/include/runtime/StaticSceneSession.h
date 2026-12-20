#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "render/scene/StaticRenderInput.h"
#include "runtime/SceneOutline.h"
#include "scene/StaticScene.h"

namespace ar::core {
class JobSystem;
}
namespace ar::runtime {
namespace detail {
struct PreparedSceneAssets;
}

enum class StaticSceneStage { Read, Parse, Validate, Asset, Save };

enum class DirectionalLightWriteOutcome : std::uint8_t {
    Unchanged = 0u,
    Updated = 1u,
};

struct StaticSceneError {
    StaticSceneStage stage;
    std::filesystem::path source;
    std::string message;
};

struct ScenePrepareView {
    const render::StaticRenderInput& input;
    // Non-null for incremental scene edits; null for full scene replacement.
    const render::StaticSceneDelta* delta = nullptr;
};

class StaticSceneSession {
public:
    // A borrowed pool must outlive closeAssetRequests/destruction. Without one, uses a private
    // deterministic synchronous pool for the existing standalone API.
    explicit StaticSceneSession(
        std::filesystem::path assetRoot,
        bool opaqueMaterials = false,
        core::JobSystem* jobs = nullptr);
    ~StaticSceneSession();

    using PrepareRender =
        std::function<std::expected<void, StaticSceneError>(const ScenePrepareView&)>;
    std::expected<void, StaticSceneError>
    open(const std::filesystem::path& source, const PrepareRender& prepareRender = {});
    // Request only stages CPU work; publishing happens through pollOpen on the owner thread.
    std::expected<std::uint64_t, StaticSceneError> requestOpen(const std::filesystem::path& source);
    std::expected<bool, StaticSceneError> pollOpen(const PrepareRender& prepareRender = {});
    [[nodiscard]] bool hasPendingOpen() const noexcept;
    void cancelOpen();
    void closeAssetRequests();
    std::expected<void, StaticSceneError> save(const std::filesystem::path& destination) const;
    [[nodiscard]] std::shared_ptr<const render::StaticRenderInput> input() const;
    [[nodiscard]] const scene::StaticScene* scene() const noexcept;
    [[nodiscard]] std::uint64_t sceneGeneration() const noexcept;
    [[nodiscard]] std::uint64_t revision() const noexcept;
    // Monotonic persistent content revision (starts at 1 on open, 0 when no active scene).
    // Advances on every accepted persistent scene edit including directional light changes,
    // without altering geometry snapshot revision() semantics.
    [[nodiscard]] std::uint64_t contentRevision() const noexcept;
    [[nodiscard]] bool isPublishing() const noexcept;
    // Nodes examined by the last accepted extraction, not total CPU work or GPU bytes.
    [[nodiscard]] std::uint64_t lastExtractionNodeCount() const noexcept;
    [[nodiscard]] const SceneOutline& sceneOutline() const noexcept;
    [[nodiscard]] std::uint64_t sceneOutlineBuildCount() const noexcept;
    [[nodiscard]] std::optional<SceneNodeDetails> findSceneNode(std::uint64_t id) const;
    [[nodiscard]] std::optional<MaterialSnapshot> findNodeMaterial(std::uint64_t id) const;
    [[nodiscard]] std::optional<std::uint64_t>
    pickNodeByRay(std::array<float, 3> rayOrigin, std::array<float, 3> rayDirection) const;

    [[nodiscard]] std::expected<void, StaticSceneError> setNodeTransform(
        std::uint64_t id,
        const scene::Transform& localTransform,
        const PrepareRender& prepareRender = {});
    [[nodiscard]] std::expected<SceneNodeDetails, StaticSceneError> updateNodeTransform(
        const TransformEditRequest& request, const PrepareRender& prepareRender = {});
    [[nodiscard]] std::expected<void, StaticSceneError> setNodeParent(
        std::uint64_t id,
        std::uint64_t newParentId,
        scene::ReparentMode mode = scene::ReparentMode::KeepLocal,
        const PrepareRender& prepareRender = {},
        std::optional<scene::Transform> localTransform = std::nullopt);
    [[nodiscard]] std::expected<void, StaticSceneError> setNodeVisibility(
        std::uint64_t id, bool visible, bool castShadows, const PrepareRender& prepareRender = {});
    [[nodiscard]] std::expected<MaterialSnapshot, StaticSceneError>
    updateNodeMaterial(const MaterialEditRequest& request, const PrepareRender& prepareRender = {});
    [[nodiscard]] std::expected<SceneNodeDetails, StaticSceneError>
    updateNodeLight(const LightEditRequest& request, const PrepareRender& prepareRender = {});
    [[nodiscard]] std::expected<SceneNodeDetails, StaticSceneError> spawnMeshNode(
        const std::filesystem::path& assetRef,
        std::string name,
        const scene::Transform& localTransform,
        std::uint64_t parentId = scene::kNoParent,
        const PrepareRender& prepareRender = {},
        SceneSubtreeSnapshot* undoSnapshot = nullptr);
    // Non-blocking async prefetch + owner-thread publication for interactive mesh node spawning.
    // Validates sceneGeneration on poll and never blocks the main loop with sleep_for.
    [[nodiscard]] std::expected<std::uint64_t, StaticSceneError>
    requestMeshPrefetch(const std::filesystem::path& assetRef);
    [[nodiscard]] std::expected<std::optional<SceneNodeDetails>, StaticSceneError>
    pollSpawnMeshNode(
        std::uint64_t prefetchId,
        std::string name,
        const scene::Transform& localTransform,
        std::uint64_t parentId = scene::kNoParent,
        const PrepareRender& prepareRender = {},
        SceneSubtreeSnapshot* undoSnapshot = nullptr);
    void cancelMeshPrefetch(std::uint64_t prefetchId);
    [[nodiscard]] std::expected<SceneNodeDetails, StaticSceneError> spawnLightNode(
        const scene::LocalLight& light,
        std::string name,
        const scene::Transform& localTransform,
        std::uint64_t parentId = scene::kNoParent,
        const PrepareRender& prepareRender = {},
        SceneSubtreeSnapshot* undoSnapshot = nullptr);
    [[nodiscard]] std::expected<SceneNodeDetails, StaticSceneError>
    renameNode(std::uint64_t id, std::string name);
    [[nodiscard]] std::expected<SceneNodeDetails, StaticSceneError> duplicateNode(
        std::uint64_t id,
        const PrepareRender& prepareRender = {},
        SceneSubtreeSnapshot* undoSnapshot = nullptr);
    [[nodiscard]] std::expected<void, StaticSceneError>
    removeNode(std::uint64_t id, const PrepareRender& prepareRender = {});
    [[nodiscard]] std::optional<SceneSubtreeSnapshot>
    captureSubtreeSnapshot(std::uint64_t rootId) const;
    [[nodiscard]] std::expected<SceneNodeDetails, StaticSceneError> restoreSubtreeSnapshot(
        const SceneSubtreeSnapshot& snapshot, const PrepareRender& prepareRender = {});
    [[nodiscard]] std::expected<void, StaticSceneError>
    setDirectionalLight(const scene::DirectionalLight& light);
    [[nodiscard]] std::expected<DirectionalLightWriteOutcome, StaticSceneError>
    applyDirectionalLight(
        const std::optional<scene::DirectionalLight>& light,
        std::optional<std::uint64_t> expectedGeneration = std::nullopt,
        std::optional<std::uint64_t> expectedContentRevision = std::nullopt);

private:
    std::expected<void, StaticSceneError>
    commitPrepared(detail::PreparedSceneAssets&& prepared, const PrepareRender& prepareRender);
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace ar::runtime
