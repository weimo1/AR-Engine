#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include "SceneAssetLoader.h"
#include "assets/StaticAssetCache.h"
#include "core/JobSystem.h"
#include "runtime/StaticSceneSession.h"
#include "scene/StaticScene.h"

namespace ar::runtime {

namespace detail {

[[nodiscard]] MaterialParameters
materialParametersFromAsset(const assets::OpaqueMaterial& mat) noexcept;
[[nodiscard]] render::MaterialOverride
toMaterialOverride(const MaterialParameters& params) noexcept;
[[nodiscard]] std::optional<std::string>
validateMaterialParameters(const MaterialParameters& params);
[[nodiscard]] MaterialParameters applySceneMaterialOverrides(
    MaterialParameters base, const scene::MaterialParameterOverrides& ov) noexcept;
[[nodiscard]] scene::MaterialParameterOverrides
toFullSceneMaterialOverrides(const MaterialParameters& params) noexcept;
[[nodiscard]] std::optional<scene::MaterialParameterOverrides> diffSceneMaterialOverrides(
    const MaterialParameters& base, const MaterialParameters& current) noexcept;

[[nodiscard]] std::expected<render::LocalLight, StaticSceneError> extractWorldLocalLight(
    std::uint64_t objectId,
    const scene::LocalLight& src,
    const std::array<float, 16>& worldMatrix,
    const std::filesystem::path& source);

} // namespace detail

struct StaticSceneSession::State {
    class EditTransaction;

    static std::expected<SceneNodeDetails, StaticSceneError> publishMesh(
        StaticSceneSession& session,
        const detail::SceneAssetLoader::LoadedMesh& loaded,
        const std::filesystem::path& assetRef,
        std::string name,
        const scene::Transform& localTransform,
        std::uint64_t parentId,
        const PrepareRender& prepareRender,
        SceneSubtreeSnapshot* undoSnapshot);

    struct Active {
        scene::StaticScene scene;
        std::filesystem::path source;
        std::unordered_map<std::uint64_t, std::shared_ptr<const assets::StaticMesh>> meshByNodeId;
        std::unordered_map<std::uint32_t, MaterialParameters> materialParamsById;
        std::unordered_map<std::uint64_t, std::uint32_t> materialIdByNodeId;
        std::unordered_map<std::uint64_t, std::uint32_t> sharedMaterialIdByNodeId;
        std::unordered_map<std::uint32_t, std::string> assetKeyBySharedMaterialId;
        std::unordered_map<std::uint32_t, MaterialParameters> assetDefaultParamsBySharedId;
        std::unordered_map<std::uint64_t, bool> isOverrideByNodeId;
        std::uint32_t nextMaterialId = 1u;
        std::shared_ptr<const render::StaticRenderInput> input;
        std::map<std::u8string, std::shared_ptr<const assets::MeshAssetVersion>> versions;
    };

    struct Extraction {
        scene::SceneChangeBatch changes;
        std::shared_ptr<const render::StaticRenderInput> input;
        std::uint64_t examined = 0u;
        render::StaticSceneDelta delta{};
    };

    State(std::filesystem::path assetRoot, bool opaqueMaterials, core::JobSystem* jobs);

    // Destruction order: loader joins borrowed work before the optional owned pool is destroyed.
    std::unique_ptr<core::JobSystem> ownedJobs;
    std::unique_ptr<detail::SceneAssetLoader> loader;
    std::optional<StaticSceneError> loaderError;
    std::unique_ptr<Active> active;
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t revision = 0u;
    std::uint64_t contentRevision = 0u;
    std::uint64_t outlineRevision = 0u;
    SceneOutline cachedOutline{};
    std::uint64_t outlineBuildCount = 0u;
    std::uint64_t extractionNodeCount = 0u;
    bool publishing = false;

    void rebuildOutline();
    [[nodiscard]] StaticSceneError busyError() const;

    [[nodiscard]] std::expected<void, StaticSceneError> callPrepare(
        const render::StaticRenderInput& input,
        const PrepareRender& callback,
        const render::StaticSceneDelta* delta = nullptr);

    [[nodiscard]] std::expected<Extraction, StaticSceneError>
    extractChanges(std::optional<std::uint32_t> changedMaterial = {});

    [[nodiscard]] std::expected<void, StaticSceneError> confirmPublication(
        scene::StaticScene& targetScene,
        const scene::SceneChangeBatch& batch,
        const render::StaticRenderInput& input,
        const render::StaticSceneDelta* delta,
        const PrepareRender& callback,
        const std::filesystem::path& source,
        bool runPrepare);

    [[nodiscard]] std::expected<bool, StaticSceneError>
    accept(Extraction&& extracted, const PrepareRender& callback);
};

} // namespace ar::runtime
