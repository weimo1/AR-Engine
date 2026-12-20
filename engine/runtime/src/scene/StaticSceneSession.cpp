#include "scene/StaticSceneState.h"

#include <chrono>
#include <thread>
#include <unordered_map>
#include <utility>

namespace ar::runtime {

StaticSceneSession::StaticSceneSession(
    std::filesystem::path assetRoot, bool opaqueMaterials, core::JobSystem* jobs)
    : m_state(std::make_unique<State>(std::move(assetRoot), opaqueMaterials, jobs)) {}

StaticSceneSession::~StaticSceneSession() = default;

std::expected<std::uint64_t, StaticSceneError>
StaticSceneSession::requestOpen(const std::filesystem::path& source) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->loader) {
        return std::unexpected(m_state->loaderError.value_or(
            StaticSceneError{
                StaticSceneStage::Validate, source, "scene asset requests are closed"}));
    }
    return m_state->loader->begin(source);
}

std::expected<bool, StaticSceneError>
StaticSceneSession::pollOpen(const PrepareRender& prepareRender) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->loader) {
        return false;
    }
    auto ready = m_state->loader->takeReady();
    if (!ready) {
        return std::unexpected(ready.error());
    }
    if (!*ready) {
        return false;
    }
    auto published = commitPrepared(std::move(**ready), prepareRender);
    if (!published) {
        return std::unexpected(published.error());
    }
    return true;
}

bool StaticSceneSession::hasPendingOpen() const noexcept {
    return m_state->loader && m_state->loader->pending();
}

void StaticSceneSession::cancelOpen() {
    if (!m_state->publishing && m_state->loader) {
        // Cancel only the pending candidate scene open; keep live scene mesh prefetches intact.
        // Old-generation prefetches are cancelled on successful scene switch (commitPrepared),
        // and all requests are cleaned up together during full shutdown (closeAssetRequests).
        m_state->loader->cancelPendingOpen();
    }
}

void StaticSceneSession::closeAssetRequests() {
    if (m_state->publishing) {
        return;
    }
    if (m_state->loader) {
        m_state->loader->cancel();
        m_state->loader.reset();
    }
    m_state->ownedJobs.reset();
}

std::expected<void, StaticSceneError>
StaticSceneSession::open(const std::filesystem::path& source, const PrepareRender& prepareRender) {
    auto requested = requestOpen(source);
    if (!requested) {
        return std::unexpected(requested.error());
    }
    while (hasPendingOpen()) {
        auto published = pollOpen(prepareRender);
        if (!published) {
            return std::unexpected(published.error());
        }
        if (*published) {
            return {};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return std::unexpected(
        StaticSceneError{StaticSceneStage::Validate, source, "scene request cancelled"});
}

std::expected<void, StaticSceneError> StaticSceneSession::commitPrepared(
    detail::PreparedSceneAssets&& prepared, const PrepareRender& prepareRender) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    auto* candidate = &prepared.scene;
    const auto& source = prepared.source;
    const auto camera = candidate->camera();
    render::StaticRenderInput input{
        {camera.position,
         camera.orientation,
         camera.verticalFovRadians,
         camera.nearPlane,
         camera.farPlane},
        {},
        std::nullopt};
    if (const auto light = candidate->directionalLight()) {
        input.directionalLight = render::DirectionalLight{
            light->direction, light->color, light->intensity, light->castShadows};
    }
    const auto allNodes = candidate->nodes();
    input.draws.reserve(allNodes.size());
    // Deduplicate asset resolution within one open() so repeated instances avoid redundant
    // canonical path syscalls while keeping full root validation on each distinct asset reference.
    std::unordered_map<std::u8string, std::shared_ptr<const assets::StaticMesh>> loadedMeshes;
    std::unordered_map<std::u8string, std::uint32_t> materialIdByAsset;
    std::unordered_map<std::uint64_t, std::shared_ptr<const assets::StaticMesh>> meshByNodeId;
    std::unordered_map<std::uint32_t, MaterialParameters> materialParamsById;
    std::unordered_map<std::uint64_t, std::uint32_t> materialIdByNodeId;
    std::unordered_map<std::uint64_t, std::uint32_t> sharedMaterialIdByNodeId;
    std::unordered_map<std::uint32_t, std::string> assetKeyBySharedMaterialId;
    std::unordered_map<std::uint32_t, MaterialParameters> assetDefaultParamsBySharedId;
    std::unordered_map<std::uint64_t, bool> isOverrideByNodeId;
    std::uint32_t nextMaterialId = 1u;
    for (const auto& node : allNodes) {
        if (!node.mesh.has_value() && !node.light.has_value()) {
            continue;
        }
        const auto world = candidate->worldMatrix(node.id);
        if (!world) {
            return std::unexpected(detail::sceneError(world.error()));
        }
        if (node.light.has_value()) {
            auto extractedLight =
                detail::extractWorldLocalLight(node.id, *node.light, *world, source);
            if (!extractedLight) {
                return std::unexpected(std::move(extractedLight.error()));
            }
            input.localLights.push_back(std::move(*extractedLight));
        }
        if (!node.mesh.has_value()) {
            continue;
        }
        const auto assetKey = node.mesh->asset.generic_u8string();
        const std::string assetKeyUtf8(assetKey.begin(), assetKey.end());
        std::shared_ptr<const assets::StaticMesh> mesh;
        std::uint32_t sharedMaterialId = 0u;
        if (const auto cached = loadedMeshes.find(assetKey); cached != loadedMeshes.end()) {
            mesh = cached->second;
            sharedMaterialId = materialIdByAsset.at(assetKey);
        } else {
            const auto loaded = prepared.meshes.find(assetKey);
            if (loaded == prepared.meshes.end()) {
                return std::unexpected(
                    StaticSceneError{
                        StaticSceneStage::Asset,
                        node.mesh->asset,
                        "missing prepared mesh for object " + std::to_string(node.id)});
            }
            mesh = loaded->second;
            sharedMaterialId = nextMaterialId++;
            loadedMeshes.emplace(assetKey, mesh);
            materialIdByAsset.emplace(assetKey, sharedMaterialId);
            const MaterialParameters assetDefaults =
                detail::materialParametersFromAsset(mesh->material);
            MaterialParameters resolvedShared = assetDefaults;
            if (const auto sharedOv = candidate->findSharedMaterialOverride(assetKeyUtf8)) {
                resolvedShared = detail::applySceneMaterialOverrides(resolvedShared, *sharedOv);
            }
            materialParamsById.emplace(sharedMaterialId, resolvedShared);
            assetKeyBySharedMaterialId.emplace(sharedMaterialId, assetKeyUtf8);
            assetDefaultParamsBySharedId.emplace(sharedMaterialId, assetDefaults);
        }
        std::uint32_t materialId = sharedMaterialId;
        bool isOverride = false;
        if (node.mesh->materialOverride && !node.mesh->materialOverride->empty()) {
            materialId = nextMaterialId++;
            isOverride = true;
            const MaterialParameters resolvedOverride = detail::applySceneMaterialOverrides(
                materialParamsById.at(sharedMaterialId), *node.mesh->materialOverride);
            materialParamsById.emplace(materialId, resolvedOverride);
        }
        meshByNodeId.emplace(node.id, mesh);
        materialIdByNodeId.emplace(node.id, materialId);
        sharedMaterialIdByNodeId.emplace(node.id, sharedMaterialId);
        isOverrideByNodeId.emplace(node.id, isOverride);
        if (node.mesh->visible) {
            input.draws.push_back(
                render::StaticDraw{
                    node.id,
                    *world,
                    std::move(mesh),
                    node.mesh->castShadows,
                    materialId,
                    detail::toMaterialOverride(materialParamsById.at(materialId))});
        }
    }
    auto ready = std::make_unique<State::Active>(State::Active{
        std::move(*candidate),
        source,
        std::move(meshByNodeId),
        std::move(materialParamsById),
        std::move(materialIdByNodeId),
        std::move(sharedMaterialIdByNodeId),
        std::move(assetKeyBySharedMaterialId),
        std::move(assetDefaultParamsBySharedId),
        std::move(isOverrideByNodeId),
        nextMaterialId,
        std::make_shared<const render::StaticRenderInput>(std::move(input)),
        std::move(prepared.versions)});
    auto initialChanges = ready->scene.prepareChanges();
    if (!initialChanges) {
        return std::unexpected(detail::sceneError(initialChanges.error()));
    }
    if (auto confirmed = m_state->confirmPublication(
            ready->scene, *initialChanges, *ready->input, nullptr, prepareRender, source, true);
        !confirmed) {
        return std::unexpected(std::move(confirmed.error()));
    }
    if (m_state->loader) {
        m_state->loader->cancelAllMeshPrefetches();
    }
    m_state->active = std::move(ready);
    m_state->extractionNodeCount = allNodes.size();
    ++m_state->sceneGeneration;
    m_state->revision = 1u;
    m_state->contentRevision = 1u;
    m_state->outlineRevision = 1u;
    m_state->rebuildOutline();
    return {};
}

std::expected<void, StaticSceneError>
StaticSceneSession::save(const std::filesystem::path& destination) const {
    if (!m_state->active) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Save, destination, "there is no active scene to save"});
    }
    if (auto saved = m_state->active->scene.save(destination); !saved) {
        return std::unexpected(detail::sceneError(std::move(saved.error())));
    }
    return {};
}

std::shared_ptr<const render::StaticRenderInput> StaticSceneSession::input() const {
    return m_state->active ? m_state->active->input : nullptr;
}

const scene::StaticScene* StaticSceneSession::scene() const noexcept {
    return m_state->active ? &m_state->active->scene : nullptr;
}

std::uint64_t StaticSceneSession::sceneGeneration() const noexcept {
    return m_state->sceneGeneration;
}

std::uint64_t StaticSceneSession::revision() const noexcept {
    return m_state->revision;
}

std::uint64_t StaticSceneSession::contentRevision() const noexcept {
    return m_state->contentRevision;
}

bool StaticSceneSession::isPublishing() const noexcept {
    return m_state->publishing;
}

std::uint64_t StaticSceneSession::lastExtractionNodeCount() const noexcept {
    return m_state->extractionNodeCount;
}

const SceneOutline& StaticSceneSession::sceneOutline() const noexcept {
    return m_state->cachedOutline;
}

std::uint64_t StaticSceneSession::sceneOutlineBuildCount() const noexcept {
    return m_state->outlineBuildCount;
}

std::optional<SceneNodeDetails> StaticSceneSession::findSceneNode(std::uint64_t id) const {
    if (!m_state->active) {
        return std::nullopt;
    }
    const auto found = m_state->active->scene.findNode(id);
    if (!found) {
        return std::nullopt;
    }
    SceneNodeDetails details{};
    details.sceneGeneration = m_state->sceneGeneration;
    details.id = found->id;
    details.parentId = found->parentId;
    details.name = found->name;
    details.position = found->localTransform.position;
    details.rotation = found->localTransform.rotation;
    details.scale = found->localTransform.scale;
    if (const auto world = m_state->active->scene.worldMatrix(found->id)) {
        details.worldMatrix = *world;
    }
    if (found->parentId != scene::kNoParent) {
        if (const auto parentWorld = m_state->active->scene.worldMatrix(found->parentId)) {
            details.parentWorldMatrix = *parentWorld;
        }
    }
    if (found->mesh) {
        details.hasMesh = true;
        const auto utf8Asset = found->mesh->asset.generic_u8string();
        details.meshAsset.assign(utf8Asset.begin(), utf8Asset.end());
        details.visible = found->mesh->visible;
        details.castShadows = found->mesh->castShadows;
    }
    details.light = found->light;
    return details;
}

} // namespace ar::runtime
