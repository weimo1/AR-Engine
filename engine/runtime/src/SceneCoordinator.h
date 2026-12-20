#pragma once
#include <string_view>
#include <variant>
#include "runtime/StaticSceneSession.h"
#include "render/lighting/DirectionalShadow.h"
#include "render/scene/StaticSceneDraw.h"
#include "core/Error.h"

namespace ar::runtime::detail {
enum class LightingIntent : std::uint8_t {
    EditScene = 0u,
    Preview = 1u,
};

struct PreparedLighting {
    std::uint64_t expectedGeneration = 0u;
    std::uint64_t expectedContentRevision = 0u;
    std::optional<scene::DirectionalLight> source;
    render::EffectiveDirectionalLight effective{};
    render::DirectionalLightingState state{};
};

struct PreparedObservation {
    render::StaticCamera camera{};
    PreparedLighting lighting{};
};

struct ScenePublication {
    std::optional<render::StaticCamera> camera;
    std::optional<render::SceneWorldBounds> bounds;
    std::optional<render::EffectiveDirectionalLight> light;
    render::DirectionalLightingState lighting{};
    std::uint32_t instanceCount = 0;
};
struct SetNodeVisibility {
    std::uint64_t id;
    bool visible;
    bool castShadows;
};
struct SetNodeTransform {
    std::uint64_t id;
    scene::Transform value;
};
struct SetNodeParent {
    std::uint64_t id;
    std::uint64_t parent;
    scene::ReparentMode mode;
    std::optional<scene::Transform> localTransform;
};
using SceneGeometryEdit = std::variant<SetNodeVisibility, SetNodeTransform, SetNodeParent>;
// Owner-thread scene state. Callbacks are synchronous borrows; no backend/parent pointer is stored.
class SceneCoordinator {
public:
    using Prepare = std::function<std::expected<ScenePublication, core::Error>(
        const render::StaticRenderInput&,
        const render::StaticSceneDelta*,
        bool full,
        bool verifyRollback)>;
    using PrepareMaterial = std::function<std::expected<void, core::Error>(
        const render::StaticRenderInput&, const render::StaticSceneDelta*)>;
    void initialize(const std::filesystem::path& root, bool opaqueMaterials, core::JobSystem* jobs);
    std::expected<std::uint64_t, core::Error>
    requestOpen(const std::filesystem::path&, bool verifyRollback);
    std::expected<bool, core::Error> pollOpen(const Prepare&);
    std::expected<SceneNodeDetails, core::Error>
    updateTransform(const TransformEditRequest&, const Prepare&);
    std::expected<void, core::Error> editGeometry(const SceneGeometryEdit&, const Prepare&);
    std::expected<MaterialSnapshot, core::Error>
    updateMaterial(const MaterialEditRequest&, const PrepareMaterial&);
    std::expected<SceneNodeDetails, core::Error>
    updateNodeLight(const LightEditRequest&, const Prepare&);
    // Start with ticket 0. Empty success means pending. Keep arguments fixed until
    // completion or cancellation. Only a successful publication creates an undo snapshot.
    [[nodiscard]] std::expected<std::optional<SceneNodeDetails>, core::Error> pollMeshSpawn(
        std::uint64_t& ticket,
        const std::filesystem::path& assetRef,
        std::string_view name,
        const scene::Transform& localTransform,
        const Prepare& prepare,
        SceneSubtreeSnapshot* undoSnapshot);
    void cancelMeshSpawn(std::uint64_t ticket);
    std::expected<SceneNodeDetails, core::Error> spawnMeshNode(
        const std::filesystem::path& assetRef,
        std::string name,
        const scene::Transform& localTransform,
        std::uint64_t parentId,
        const Prepare& prepare,
        SceneSubtreeSnapshot* undoSnapshot = nullptr);
    std::expected<SceneNodeDetails, core::Error> spawnLightNode(
        const scene::LocalLight& light,
        std::string name,
        const scene::Transform& localTransform,
        std::uint64_t parentId,
        const Prepare& prepare,
        SceneSubtreeSnapshot* undoSnapshot = nullptr);
    std::expected<SceneNodeDetails, core::Error> renameNode(std::uint64_t id, std::string name);
    std::expected<SceneNodeDetails, core::Error> duplicateNode(
        std::uint64_t id, const Prepare& prepare, SceneSubtreeSnapshot* undoSnapshot = nullptr);
    std::expected<void, core::Error> removeNode(std::uint64_t id, const Prepare& prepare);
    [[nodiscard]] std::optional<SceneSubtreeSnapshot>
    captureSubtreeSnapshot(std::uint64_t rootId) const;
    std::expected<SceneNodeDetails, core::Error>
    restoreSubtreeSnapshot(const SceneSubtreeSnapshot& snapshot, const Prepare& prepare);
    std::expected<void, core::Error> save(const std::filesystem::path&) const;
    [[nodiscard]] bool hasSession() const noexcept {
        return m_session != nullptr;
    }
    [[nodiscard]] bool hasActiveScene() const noexcept {
        return m_session != nullptr && m_session->scene() != nullptr;
    }
    [[nodiscard]] bool hasPendingOpen() const noexcept;
    [[nodiscard]] const std::optional<core::Error>& lastError() const noexcept {
        return m_error;
    }
    [[nodiscard]] const ScenePublication& published() const noexcept {
        return m_published;
    }
    [[nodiscard]] std::optional<render::DirectionalLight>
    sceneDirectionalLightOverride() const noexcept;
    [[nodiscard]] std::shared_ptr<const render::StaticRenderInput> input() const;
    [[nodiscard]] std::uint64_t generation() const noexcept;
    [[nodiscard]] std::uint64_t contentRevision() const noexcept;
    [[nodiscard]] const SceneOutline& outline() const noexcept;
    [[nodiscard]] std::uint64_t outlineBuildCount() const noexcept;
    [[nodiscard]] std::optional<SceneNodeDetails> findNode(std::uint64_t) const;
    [[nodiscard]] std::optional<MaterialSnapshot> findMaterial(std::uint64_t) const;
    [[nodiscard]] std::optional<std::uint64_t>
    pickNodeByRay(std::array<float, 3> rayOrigin, std::array<float, 3> rayDirection) const;
    void closeAssetRequests();
    // Called only after the caller has validated/applied the complete backend update.
    void acceptCamera(const render::StaticCamera& camera) noexcept {
        m_published.camera = camera;
    }
    // Publishes validated directional lighting. EditScene requires an active scene and commits
    // source write BEFORE mutating m_published; Preview updates published state without mutating
    // persistent scene data or contentRevision. Returns true when persistent content changed.
    [[nodiscard]] std::expected<bool, core::Error>
    publishLighting(const PreparedLighting& candidate, LightingIntent intent);
    // Publishes camera + directional lighting atomically under the same EditScene / Preview rules;
    // on failure neither camera nor lighting is mutated.
    [[nodiscard]] std::expected<bool, core::Error>
    publishObservation(const PreparedObservation& candidate, LightingIntent intent);
    void initializeLighting(const render::DirectionalLightingState& state) noexcept {
        m_published.lighting = state;
    }

private:
    template <class T, class Edit>
    std::expected<T, core::Error> publishEdit(const Prepare& prepare, Edit&& edit);
    std::unique_ptr<StaticSceneSession> m_session;
    std::filesystem::path m_pendingSource;
    bool m_verifyRollback = false;
    bool m_publishingLighting = false;
    std::optional<core::Error> m_error;
    ScenePublication m_published;
};
} // namespace ar::runtime::detail
