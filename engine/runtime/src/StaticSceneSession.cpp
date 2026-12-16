#include "runtime/StaticSceneSession.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

#include "RuntimeTestHooks.h"
#include "SceneAssetLoader.h"
#include "assets/StaticAssetCache.h"
#include "core/JobSystem.h"
#include "core/Profile.h"
#include "scene/StaticScene.h"

namespace ar::runtime {
#if defined(AR_ENABLE_TEST_HOOKS)
namespace {
std::atomic<const char*> gFailNextDirectionalLightWriteMessage{nullptr};
} // namespace

namespace detail {
void failNextDirectionalLightWriteForTesting(const char* message) noexcept {
    gFailNextDirectionalLightWriteMessage.store(message, std::memory_order_release);
}
} // namespace detail
#endif

namespace {

using detail::sceneError;

scene::AlphaMode toSceneAlphaMode(assets::AlphaMode mode) noexcept {
    switch (mode) {
    case assets::AlphaMode::Mask:
        return scene::AlphaMode::Mask;
    case assets::AlphaMode::Blend:
        return scene::AlphaMode::Blend;
    case assets::AlphaMode::Opaque:
    default:
        return scene::AlphaMode::Opaque;
    }
}

render::AlphaMode toRenderAlphaMode(scene::AlphaMode mode) noexcept {
    switch (mode) {
    case scene::AlphaMode::Mask:
        return render::AlphaMode::Mask;
    case scene::AlphaMode::Blend:
        return render::AlphaMode::Blend;
    case scene::AlphaMode::Opaque:
    default:
        return render::AlphaMode::Opaque;
    }
}

MaterialParameters materialParametersFromAsset(const assets::OpaqueMaterial& mat) noexcept {
    return MaterialParameters{
        mat.baseColorFactor,
        mat.metallicFactor,
        mat.roughnessFactor,
        mat.emissiveFactor,
        mat.normalScale,
        mat.occlusionStrength,
        mat.doubleSided,
        mat.uvScaleOffset,
        toSceneAlphaMode(mat.alphaMode),
        mat.alphaCutoff};
}

render::MaterialOverride toMaterialOverride(const MaterialParameters& params) noexcept {
    return render::MaterialOverride{
        params.baseColorFactor,
        params.metallicFactor,
        params.roughnessFactor,
        params.emissiveFactor,
        params.normalScale,
        params.occlusionStrength,
        params.doubleSided,
        params.uvScaleOffset,
        toRenderAlphaMode(params.alphaMode),
        params.alphaCutoff};
}

std::optional<std::string> validateMaterialParameters(const MaterialParameters& params) {
    const auto finite = [](float v) { return std::isfinite(v); };
    if (!std::ranges::all_of(params.baseColorFactor, finite) ||
        !std::ranges::all_of(params.emissiveFactor, finite) ||
        !std::ranges::all_of(params.uvScaleOffset, finite) || !finite(params.metallicFactor) ||
        !finite(params.roughnessFactor) || !finite(params.normalScale) ||
        !finite(params.occlusionStrength) || !finite(params.alphaCutoff)) {
        return "material parameters contain non-finite values";
    }
    if (params.alphaMode != scene::AlphaMode::Opaque &&
        params.alphaMode != scene::AlphaMode::Mask && params.alphaMode != scene::AlphaMode::Blend) {
        return "alphaMode must be Opaque, Mask, or Blend";
    }
    if (params.alphaCutoff < 0.F) {
        return "alphaCutoff must be finite and non-negative";
    }
    for (float c : params.baseColorFactor) {
        if (c < 0.F || c > 1.F) {
            return "baseColorFactor channels must lie in [0, 1]";
        }
    }
    if (params.metallicFactor < 0.F || params.metallicFactor > 1.F) {
        return "metallicFactor must lie in [0, 1]";
    }
    if (params.roughnessFactor < 0.F || params.roughnessFactor > 1.F) {
        return "roughnessFactor must lie in [0, 1]";
    }
    for (float e : params.emissiveFactor) {
        if (e < 0.F || e > 65504.F) {
            return "emissiveFactor channels must lie in [0, 65504]";
        }
    }
    if (params.normalScale < 0.F || params.normalScale > 4.F) {
        return "normalScale must lie in [0, 4]";
    }
    if (params.occlusionStrength < 0.F || params.occlusionStrength > 1.F) {
        return "occlusionStrength must lie in [0, 1]";
    }
    if (std::abs(params.uvScaleOffset[0]) <= 1e-6F || std::abs(params.uvScaleOffset[1]) <= 1e-6F) {
        return "uvScale components must be non-zero";
    }
    return std::nullopt;
}

MaterialParameters applySceneMaterialOverrides(
    MaterialParameters base, const scene::MaterialParameterOverrides& ov) noexcept {
    if (ov.baseColorFactor) {
        base.baseColorFactor = *ov.baseColorFactor;
    }
    if (ov.metallicFactor) {
        base.metallicFactor = *ov.metallicFactor;
    }
    if (ov.roughnessFactor) {
        base.roughnessFactor = *ov.roughnessFactor;
    }
    if (ov.emissiveFactor) {
        base.emissiveFactor = *ov.emissiveFactor;
    }
    if (ov.normalScale) {
        base.normalScale = *ov.normalScale;
    }
    if (ov.occlusionStrength) {
        base.occlusionStrength = *ov.occlusionStrength;
    }
    if (ov.doubleSided) {
        base.doubleSided = *ov.doubleSided;
    }
    if (ov.uvScaleOffset) {
        base.uvScaleOffset = *ov.uvScaleOffset;
    }
    if (ov.alphaMode) {
        base.alphaMode = *ov.alphaMode;
    }
    if (ov.alphaCutoff) {
        base.alphaCutoff = *ov.alphaCutoff;
    }
    return base;
}

scene::MaterialParameterOverrides
toFullSceneMaterialOverrides(const MaterialParameters& params) noexcept {
    return scene::MaterialParameterOverrides{
        params.baseColorFactor,
        params.metallicFactor,
        params.roughnessFactor,
        params.emissiveFactor,
        params.normalScale,
        params.occlusionStrength,
        params.doubleSided,
        params.uvScaleOffset,
        params.alphaMode,
        params.alphaCutoff};
}

std::optional<scene::MaterialParameterOverrides> diffSceneMaterialOverrides(
    const MaterialParameters& base, const MaterialParameters& current) noexcept {
    scene::MaterialParameterOverrides diff{};
    if (current.baseColorFactor != base.baseColorFactor) {
        diff.baseColorFactor = current.baseColorFactor;
    }
    if (current.metallicFactor != base.metallicFactor) {
        diff.metallicFactor = current.metallicFactor;
    }
    if (current.roughnessFactor != base.roughnessFactor) {
        diff.roughnessFactor = current.roughnessFactor;
    }
    if (current.emissiveFactor != base.emissiveFactor) {
        diff.emissiveFactor = current.emissiveFactor;
    }
    if (current.normalScale != base.normalScale) {
        diff.normalScale = current.normalScale;
    }
    if (current.occlusionStrength != base.occlusionStrength) {
        diff.occlusionStrength = current.occlusionStrength;
    }
    if (current.doubleSided != base.doubleSided) {
        diff.doubleSided = current.doubleSided;
    }
    if (current.uvScaleOffset != base.uvScaleOffset) {
        diff.uvScaleOffset = current.uvScaleOffset;
    }
    if (current.alphaMode != base.alphaMode) {
        diff.alphaMode = current.alphaMode;
    }
    if (current.alphaCutoff != base.alphaCutoff) {
        diff.alphaCutoff = current.alphaCutoff;
    }
    if (diff.empty()) {
        return std::nullopt;
    }
    return diff;
}

render::LocalLightKind toRenderLocalLightKind(scene::LocalLightKind kind) noexcept {
    return (kind == scene::LocalLightKind::Spot) ? render::LocalLightKind::Spot
                                                 : render::LocalLightKind::Point;
}

std::expected<render::LocalLight, StaticSceneError> extractWorldLocalLight(
    std::uint64_t objectId,
    const scene::LocalLight& src,
    const std::array<float, 16>& worldMatrix,
    const std::filesystem::path& source) {
    render::LocalLight out{};
    out.objectId = objectId;
    out.kind = toRenderLocalLightKind(src.kind);
    out.worldPosition = {worldMatrix[12], worldMatrix[13], worldMatrix[14]};
    // Local -Z propagation axis transformed by node world matrix (handles non-uniform parent
    // scale).
    const glm::vec3 rawDir{-worldMatrix[8], -worldMatrix[9], -worldMatrix[10]};
    const float dirLen = glm::length(rawDir);
    if (!std::isfinite(dirLen) || dirLen <= 1e-6F) {
        if (src.kind == scene::LocalLightKind::Spot) {
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Validate,
                    source,
                    "spot light node " + std::to_string(objectId) + " has singular world Z axis"});
        }
        out.worldDirection = {0.F, 0.F, -1.F};
    } else {
        const glm::vec3 unitDir = rawDir / dirLen;
        out.worldDirection = {unitDir.x, unitDir.y, unitDir.z};
    }
    out.color = src.color;
    out.intensity = src.intensity;
    out.range = src.range;
    out.innerConeRadians = src.innerConeRadians;
    out.outerConeRadians = src.outerConeRadians;
    out.enabled = src.enabled;
    return out;
}

} // namespace

struct StaticSceneSession::State {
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

    State(std::filesystem::path assetRoot, bool opaqueMaterials, core::JobSystem* jobs) {
        if (!jobs) {
            auto pool = core::JobSystem::create({});
            if (!pool) {
                loaderError =
                    StaticSceneError{StaticSceneStage::Asset, assetRoot, pool.error().message};
                return;
            }
            ownedJobs = std::move(*pool);
            jobs = ownedJobs.get();
        }
        auto created =
            detail::SceneAssetLoader::create(std::move(assetRoot), opaqueMaterials, *jobs);
        if (!created) {
            loaderError = created.error();
        } else {
            loader = std::move(*created);
        }
    }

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

    void rebuildOutline() {
        AR_PROFILE_SCOPE_N("Editor.SceneOutline");
        if (!active) {
            cachedOutline = SceneOutline{};
            return;
        }
        SceneOutline rebuilt{};
        rebuilt.sceneGeneration = sceneGeneration;
        rebuilt.revision = outlineRevision;
        const auto allNodes = active->scene.nodes();
        rebuilt.nodes.reserve(allNodes.size());
        for (const auto& node : allNodes) {
            std::string assetStem;
            if (node.mesh) {
                const auto u8Stem = node.mesh->asset.stem().generic_u8string();
                assetStem.assign(u8Stem.begin(), u8Stem.end());
            }
            rebuilt.nodes.push_back(
                SceneOutlineNode{
                    node.id,
                    node.parentId,
                    node.name,
                    std::move(assetStem),
                    node.mesh.has_value(),
                    node.mesh ? node.mesh->visible : true,
                    node.mesh ? node.mesh->castShadows : false,
                    node.light.has_value(),
                    node.light ? node.light->kind : scene::LocalLightKind::Point,
                    node.light ? node.light->enabled : false});
        }
        cachedOutline = std::move(rebuilt);
        ++outlineBuildCount;
    }

    StaticSceneError busyError() const {
        return {
            StaticSceneStage::Validate,
            active ? active->source : std::filesystem::path{},
            "Scene edits cannot re-enter PrepareRender"};
    }
    std::expected<void, StaticSceneError> callPrepare(
        const render::StaticRenderInput& input,
        const PrepareRender& callback,
        const render::StaticSceneDelta* delta = nullptr) {
        if (!callback) {
            return {};
        }
        if (publishing) {
            return std::unexpected(busyError());
        }
        struct Reset {
            State& owner;
            ~Reset() {
                owner.publishing = false;
            }
        } reset{*this};
        publishing = true;
        return callback(ScenePrepareView{input, delta});
    }
    struct Extraction {
        scene::SceneChangeBatch changes;
        std::shared_ptr<const render::StaticRenderInput> input;
        std::uint64_t examined = 0;
        render::StaticSceneDelta delta{};
    };
    std::expected<Extraction, StaticSceneError>
    extractChanges(std::optional<std::uint32_t> changedMaterial = {}) {
        auto batch = active->scene.prepareChanges();
        if (!batch) {
            return std::unexpected(sceneError(batch.error()));
        }
        Extraction result{std::move(*batch), active->input, 0};
        std::vector<std::uint64_t> ids;
        ids.reserve(result.changes.entries().size());
        for (const auto& change : result.changes.entries()) {
            ids.push_back(change.node.id);
        }
        if (changedMaterial) {
            for (const auto& [id, material] : active->materialIdByNodeId) {
                if (material == *changedMaterial) {
                    ids.push_back(id);
                }
            }
        }
        std::ranges::sort(ids);
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        if (ids.empty()) {
            return result;
        }
        auto candidate = std::make_shared<render::StaticRenderInput>(*active->input);
        const auto changes = result.changes.entries();
        bool localLightsDirty = false;
        for (const auto id : ids) {
            const auto change = std::lower_bound(
                changes.begin(),
                changes.end(),
                id,
                [](const scene::SceneChange& a, std::uint64_t b) { return a.node.id < b; });
            std::optional<scene::SceneNode> materialNode;
            std::array<float, 16> world{};
            const scene::SceneNode* node;
            if (change != changes.end() && change->node.id == id) {
                node = &change->node;
                world = change->worldMatrix;
            } else {
                materialNode = active->scene.findNode(id);
                if (!materialNode) {
                    return std::unexpected(
                        StaticSceneError{
                            StaticSceneStage::Validate,
                            active->source,
                            "material references unknown node"});
                }
                auto matrix = active->scene.worldMatrix(id);
                if (!matrix) {
                    return std::unexpected(sceneError(matrix.error()));
                }
                node = &*materialNode;
                world = *matrix;
            }
            ++result.examined;

            // Independent local light extraction: never depends on node->mesh.
            auto lightIt = std::lower_bound(
                candidate->localLights.begin(),
                candidate->localLights.end(),
                id,
                [](const render::LocalLight& a, std::uint64_t b) { return a.objectId < b; });
            const bool lightExists =
                lightIt != candidate->localLights.end() && lightIt->objectId == id;
            if (node->light.has_value()) {
                auto extractedLight =
                    extractWorldLocalLight(id, *node->light, world, active->source);
                if (!extractedLight) {
                    return std::unexpected(std::move(extractedLight.error()));
                }
                if (lightExists) {
                    if (*lightIt != *extractedLight) {
                        *lightIt = *extractedLight;
                        localLightsDirty = true;
                    }
                } else {
                    candidate->localLights.insert(lightIt, *extractedLight);
                    localLightsDirty = true;
                }
            } else if (lightExists) {
                candidate->localLights.erase(lightIt);
                localLightsDirty = true;
            }

            auto draw = std::lower_bound(
                candidate->draws.begin(),
                candidate->draws.end(),
                id,
                [](const render::StaticDraw& a, std::uint64_t b) { return a.objectId < b; });
            const bool exists = draw != candidate->draws.end() && draw->objectId == id;
            if (!node->mesh || !node->mesh->visible) {
                if (exists) {
                    result.delta.removed.push_back(id);
                    candidate->draws.erase(draw);
                }
                continue;
            }
            const auto mesh = active->meshByNodeId.find(id);
            const auto material = active->materialIdByNodeId.find(id);
            if (mesh == active->meshByNodeId.end() ||
                material == active->materialIdByNodeId.end()) {
                return std::unexpected(
                    StaticSceneError{
                        StaticSceneStage::Asset,
                        active->source,
                        "changed node has no resolved mesh/material"});
            }
            const auto params = active->materialParamsById.find(material->second);
            if (params == active->materialParamsById.end()) {
                return std::unexpected(
                    StaticSceneError{
                        StaticSceneStage::Validate,
                        active->source,
                        "changed node references unknown material"});
            }
            render::StaticDraw updated{
                id,
                world,
                mesh->second,
                node->mesh->castShadows,
                material->second,
                toMaterialOverride(params->second)};
            result.delta.upserts.push_back(updated);
            if (exists) {
                *draw = std::move(updated);
            } else {
                candidate->draws.insert(draw, std::move(updated));
            }
        }
        if (localLightsDirty) {
            result.delta.localLights = candidate->localLights;
        }
        result.input = std::move(candidate);
        return result;
    }
    std::expected<bool, StaticSceneError>
    accept(Extraction&& extracted, const PrepareRender& callback) {
        if (!active->scene.canAcknowledgeChanges(extracted.changes)) {
            return std::unexpected(StaticSceneError{
                StaticSceneStage::Validate,
                active->source,
                "foreign or stale scene change batch"});
        }
        const bool changed = extracted.examined != 0;
        if (changed) {
            if (auto prepared = callPrepare(*extracted.input, callback, &extracted.delta);
                !prepared) {
                return std::unexpected(prepared.error());
            }
        }
        // Pre-validated above and re-entrant mutation is blocked while publishing.
        if (auto ack = active->scene.acknowledgeChanges(extracted.changes); !ack) {
            return std::unexpected(sceneError(ack.error()));
        }
        active->input = std::move(extracted.input);
        extractionNodeCount = extracted.examined;
        return changed;
    }
};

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
        m_state->loader->cancel();
    }
}
void StaticSceneSession::closeAssetRequests() {
    if (m_state->publishing) {
        return;
    }
    m_state->loader.reset();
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
            return std::unexpected(sceneError(world.error()));
        }
        if (node.light.has_value()) {
            auto extractedLight = extractWorldLocalLight(node.id, *node.light, *world, source);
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
            const MaterialParameters assetDefaults = materialParametersFromAsset(mesh->material);
            MaterialParameters resolvedShared = assetDefaults;
            if (const auto sharedOv = candidate->findSharedMaterialOverride(assetKeyUtf8)) {
                resolvedShared = applySceneMaterialOverrides(resolvedShared, *sharedOv);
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
            const MaterialParameters resolvedOverride = applySceneMaterialOverrides(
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
                    toMaterialOverride(materialParamsById.at(materialId))});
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
        return std::unexpected(sceneError(initialChanges.error()));
    }
    if (!ready->scene.canAcknowledgeChanges(*initialChanges)) {
        return std::unexpected(StaticSceneError{
            StaticSceneStage::Validate, source, "foreign or stale scene change batch"});
    }
    if (auto accepted = m_state->callPrepare(*ready->input, prepareRender); !accepted) {
        return accepted;
    }
    if (auto ack = ready->scene.acknowledgeChanges(*initialChanges); !ack) {
        return std::unexpected(sceneError(ack.error()));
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
        return std::unexpected(sceneError(std::move(saved.error())));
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

std::optional<std::uint64_t> StaticSceneSession::pickNodeByRay(
    std::array<float, 3> rayOrigin, std::array<float, 3> rayDirection) const {
    if (!m_state->active || !m_state->active->input) {
        return std::nullopt;
    }
    const glm::vec3 origin(rayOrigin[0], rayOrigin[1], rayOrigin[2]);
    glm::vec3 dir(rayDirection[0], rayDirection[1], rayDirection[2]);
    const float dirLen = glm::length(dir);
    if (!std::isfinite(dirLen) || dirLen <= 1e-6F) {
        return std::nullopt;
    }
    dir /= dirLen;

    std::optional<std::uint64_t> bestId;
    float bestDistance = std::numeric_limits<float>::infinity();

    for (const auto& draw : m_state->active->input->draws) {
        if (!draw.mesh || draw.mesh->vertices.empty()) {
            continue;
        }
        glm::vec3 localMin(std::numeric_limits<float>::infinity());
        glm::vec3 localMax(-std::numeric_limits<float>::infinity());
        for (const auto& v : draw.mesh->vertices) {
            localMin.x = std::min(localMin.x, v.position[0]);
            localMin.y = std::min(localMin.y, v.position[1]);
            localMin.z = std::min(localMin.z, v.position[2]);
            localMax.x = std::max(localMax.x, v.position[0]);
            localMax.y = std::max(localMax.y, v.position[1]);
            localMax.z = std::max(localMax.z, v.position[2]);
        }
        // Pad degenerate thin planes slightly so flat quads remain pickable.
        constexpr float kMinHalfExtent = 1e-3F;
        for (int axis = 0; axis < 3; ++axis) {
            if (localMax[axis] - localMin[axis] < kMinHalfExtent * 2.F) {
                localMin[axis] -= kMinHalfExtent;
                localMax[axis] += kMinHalfExtent;
            }
        }

        const glm::mat4 model = glm::make_mat4(draw.modelMatrix.data());
        const float det = glm::determinant(model);
        if (!std::isfinite(det) || std::abs(det) <= 1e-12F) {
            continue;
        }
        const glm::mat4 invModel = glm::inverse(model);
        const glm::vec3 localOrigin = glm::vec3(invModel * glm::vec4(origin, 1.F));
        const glm::vec3 localDir = glm::vec3(invModel * glm::vec4(dir, 0.F));

        float tMin = 0.F;
        float tMax = std::numeric_limits<float>::infinity();
        bool hit = true;
        for (int axis = 0; axis < 3; ++axis) {
            if (std::abs(localDir[axis]) <= 1e-8F) {
                if (localOrigin[axis] < localMin[axis] || localOrigin[axis] > localMax[axis]) {
                    hit = false;
                    break;
                }
            } else {
                const float invD = 1.F / localDir[axis];
                float t0 = (localMin[axis] - localOrigin[axis]) * invD;
                float t1 = (localMax[axis] - localOrigin[axis]) * invD;
                if (t0 > t1) {
                    std::swap(t0, t1);
                }
                tMin = std::max(tMin, t0);
                tMax = std::min(tMax, t1);
                if (tMin > tMax) {
                    hit = false;
                    break;
                }
            }
        }
        if (!hit || tMax < 0.F) {
            continue;
        }
        const float tLocal = tMin >= 0.F ? tMin : tMax;
        const glm::vec3 hitLocal = localOrigin + localDir * tLocal;
        const glm::vec3 hitWorld = glm::vec3(model * glm::vec4(hitLocal, 1.F));
        const float worldDist = glm::dot(hitWorld - origin, dir);
        if (worldDist >= 0.F && worldDist < bestDistance) {
            bestDistance = worldDist;
            bestId = draw.objectId;
        }
    }
    return bestId;
}

std::expected<SceneNodeDetails, StaticSceneError> StaticSceneSession::updateNodeTransform(
    const TransformEditRequest& request, const PrepareRender& prepareRender) {
    if (!m_state->active) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    if (request.sceneGeneration != m_state->sceneGeneration) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                m_state->active->source,
                "stale sceneGeneration in transform edit request"});
    }
    const scene::Transform target{request.position, request.rotation, request.scale};
    if (auto updated = setNodeTransform(request.objectId, target, prepareRender); !updated) {
        return std::unexpected(std::move(updated.error()));
    }
    const auto details = findSceneNode(request.objectId);
    if (!details) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                m_state->active->source,
                "transformed node disappeared"});
    }
    return *details;
}

std::expected<void, StaticSceneError> StaticSceneSession::setNodeTransform(
    std::uint64_t id, const scene::Transform& localTransform, const PrepareRender& prepareRender) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    const auto previous = m_state->active->scene.findNode(id);
    if (!previous) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate, m_state->active->source, "unknown object ID"});
    }
    if (auto updated = m_state->active->scene.setLocalTransform(id, localTransform); !updated) {
        return std::unexpected(sceneError(std::move(updated.error())));
    }
    auto extracted = m_state->extractChanges();
    if (!extracted) {
        static_cast<void>(m_state->active->scene.setLocalTransform(id, previous->localTransform));
        return std::unexpected(extracted.error());
    }
    auto accepted = m_state->accept(std::move(*extracted), prepareRender);
    if (!accepted) {
        static_cast<void>(m_state->active->scene.setLocalTransform(id, previous->localTransform));
        return std::unexpected(accepted.error());
    }
    if (!*accepted) {
        return {};
    }
    ++m_state->revision;
    ++m_state->contentRevision;
    return {};
}

std::expected<void, StaticSceneError> StaticSceneSession::setNodeParent(
    std::uint64_t id,
    std::uint64_t newParentId,
    scene::ReparentMode mode,
    const PrepareRender& prepareRender,
    std::optional<scene::Transform> localTransform) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    const auto previous = m_state->active->scene.findNode(id);
    if (!previous) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate, m_state->active->source, "unknown object ID"});
    }
    if (auto updated = m_state->active->scene.setParent(id, newParentId, mode); !updated) {
        return std::unexpected(sceneError(std::move(updated.error())));
    }
    if (localTransform) {
        if (auto updated = m_state->active->scene.setLocalTransform(id, *localTransform);
            !updated) {
            static_cast<void>(m_state->active->scene.setParent(
                id, previous->parentId, scene::ReparentMode::KeepLocal));
            static_cast<void>(
                m_state->active->scene.setLocalTransform(id, previous->localTransform));
            return std::unexpected(sceneError(std::move(updated.error())));
        }
    }
    auto extracted = m_state->extractChanges();
    if (!extracted) {
        static_cast<void>(m_state->active->scene.setParent(
            id, previous->parentId, scene::ReparentMode::KeepLocal));
        static_cast<void>(m_state->active->scene.setLocalTransform(id, previous->localTransform));
        return std::unexpected(extracted.error());
    }
    auto accepted = m_state->accept(std::move(*extracted), prepareRender);
    if (!accepted) {
        static_cast<void>(m_state->active->scene.setParent(
            id, previous->parentId, scene::ReparentMode::KeepLocal));
        static_cast<void>(m_state->active->scene.setLocalTransform(id, previous->localTransform));
        return std::unexpected(accepted.error());
    }
    if (!*accepted) {
        return {};
    }
    ++m_state->revision;
    ++m_state->contentRevision;
    ++m_state->outlineRevision;
    m_state->rebuildOutline();
    return {};
}

std::expected<void, StaticSceneError> StaticSceneSession::setNodeVisibility(
    std::uint64_t id, bool visible, bool castShadows, const PrepareRender& prepareRender) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    const auto previous = m_state->active->scene.findNode(id);
    if (!previous || !previous->mesh.has_value()) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                m_state->active->source,
                "object does not exist or has no MeshRenderer"});
    }
    if (auto updated = m_state->active->scene.setMeshVisibility(id, visible, castShadows);
        !updated) {
        return std::unexpected(sceneError(std::move(updated.error())));
    }
    auto extracted = m_state->extractChanges();
    if (!extracted) {
        static_cast<void>(m_state->active->scene.setMeshVisibility(
            id, previous->mesh->visible, previous->mesh->castShadows));
        return std::unexpected(extracted.error());
    }
    auto accepted = m_state->accept(std::move(*extracted), prepareRender);
    if (!accepted) {
        static_cast<void>(m_state->active->scene.setMeshVisibility(
            id, previous->mesh->visible, previous->mesh->castShadows));
        return std::unexpected(accepted.error());
    }
    if (!*accepted) {
        return {};
    }
    ++m_state->revision;
    ++m_state->contentRevision;
    ++m_state->outlineRevision;
    m_state->rebuildOutline();
    return {};
}

std::optional<MaterialSnapshot> StaticSceneSession::findNodeMaterial(std::uint64_t id) const {
    if (!m_state->active) {
        return std::nullopt;
    }
    const auto& active = *m_state->active;
    const auto meshIt = active.meshByNodeId.find(id);
    const auto matIdIt = active.materialIdByNodeId.find(id);
    if (meshIt == active.meshByNodeId.end() || matIdIt == active.materialIdByNodeId.end()) {
        return std::nullopt;
    }
    const std::uint32_t matId = matIdIt->second;
    const auto paramIt = active.materialParamsById.find(matId);
    if (paramIt == active.materialParamsById.end()) {
        return std::nullopt;
    }
    std::uint32_t affected = 0u;
    for (const auto& [nodeId, assignedId] : active.materialIdByNodeId) {
        (void)nodeId;
        if (assignedId == matId) {
            ++affected;
        }
    }
    const auto ovIt = active.isOverrideByNodeId.find(id);
    const auto& assetMat = meshIt->second->material;
    return MaterialSnapshot{
        m_state->sceneGeneration,
        id,
        matId,
        affected,
        ovIt != active.isOverrideByNodeId.end() && ovIt->second,
        assetMat.normalTexture.has_value(),
        assetMat.emissiveTexture.has_value(),
        assetMat.occlusionTexture.has_value(),
        paramIt->second};
}

std::expected<MaterialSnapshot, StaticSceneError> StaticSceneSession::updateNodeMaterial(
    const MaterialEditRequest& request, const PrepareRender& prepareRender) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    auto& active = *m_state->active;
    if (request.sceneGeneration != m_state->sceneGeneration) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                active.source,
                "stale sceneGeneration in material edit request"});
    }
    const auto matIdIt = active.materialIdByNodeId.find(request.objectId);
    if (matIdIt == active.materialIdByNodeId.end()) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                active.source,
                "object does not exist or has no editable material"});
    }
    const std::uint32_t currentMatId = matIdIt->second;
    if (request.expectedMaterialId != 0u && request.expectedMaterialId != currentMatId) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                active.source,
                "expectedMaterialId does not match node's active material"});
    }
    if (request.scope != MaterialEditScope::RestoreShared) {
        if (const auto err = validateMaterialParameters(request.parameters); err.has_value()) {
            return std::unexpected(
                StaticSceneError{StaticSceneStage::Validate, active.source, *err});
        }
    }

    const MaterialParameters prevParams = active.materialParamsById.at(currentMatId);
    const bool prevIsOverride = active.isOverrideByNodeId[request.objectId];
    const std::uint32_t prevNextId = active.nextMaterialId;
    const std::uint32_t sharedMatId = active.sharedMaterialIdByNodeId.at(request.objectId);
    const auto prevNodeSceneState = active.scene.findNode(request.objectId);
    const std::optional<scene::MaterialParameterOverrides> prevNodeOverride =
        (prevNodeSceneState && prevNodeSceneState->mesh)
            ? prevNodeSceneState->mesh->materialOverride
            : std::nullopt;
    const auto sharedKeyIt = active.assetKeyBySharedMaterialId.find(sharedMatId);
    const std::optional<std::string> sharedAssetKey =
        sharedKeyIt != active.assetKeyBySharedMaterialId.end()
            ? std::optional<std::string>(sharedKeyIt->second)
            : std::nullopt;
    const std::optional<scene::MaterialParameterOverrides> prevSharedOverride =
        sharedAssetKey ? active.scene.findSharedMaterialOverride(*sharedAssetKey) : std::nullopt;

    std::uint32_t targetMatId = currentMatId;
    bool createdNewId = false;
    bool erasedOldOverrideId = false;

    if (request.scope == MaterialEditScope::RestoreShared) {
        if (!prevIsOverride && currentMatId == sharedMatId) {
            return *findNodeMaterial(request.objectId);
        }
        targetMatId = sharedMatId;
        active.materialIdByNodeId[request.objectId] = sharedMatId;
        active.isOverrideByNodeId[request.objectId] = false;
        std::uint32_t remainingRefs = 0u;
        for (const auto& [nodeId, assignedId] : active.materialIdByNodeId) {
            (void)nodeId;
            if (assignedId == currentMatId) {
                ++remainingRefs;
            }
        }
        if (currentMatId != sharedMatId && remainingRefs == 0u) {
            active.materialParamsById.erase(currentMatId);
            erasedOldOverrideId = true;
        }
        static_cast<void>(active.scene.setNodeMaterialOverride(request.objectId, std::nullopt));
    } else if (request.scope == MaterialEditScope::InstanceOverride) {
        std::uint32_t sharers = 0u;
        for (const auto& [nodeId, assignedId] : active.materialIdByNodeId) {
            (void)nodeId;
            if (assignedId == currentMatId) {
                ++sharers;
            }
        }
        if (prevIsOverride && sharers == 1u) {
            active.materialParamsById[currentMatId] = request.parameters;
        } else {
            targetMatId = active.nextMaterialId++;
            createdNewId = true;
            active.materialParamsById.emplace(targetMatId, request.parameters);
            active.materialIdByNodeId[request.objectId] = targetMatId;
            active.isOverrideByNodeId[request.objectId] = true;
        }
        static_cast<void>(active.scene.setNodeMaterialOverride(
            request.objectId, toFullSceneMaterialOverrides(request.parameters)));
    } else {
        active.materialParamsById[currentMatId] = request.parameters;
        if (prevIsOverride) {
            static_cast<void>(active.scene.setNodeMaterialOverride(
                request.objectId, toFullSceneMaterialOverrides(request.parameters)));
        } else if (sharedAssetKey) {
            const auto defIt = active.assetDefaultParamsBySharedId.find(sharedMatId);
            const std::optional<scene::MaterialParameterOverrides> diff =
                defIt != active.assetDefaultParamsBySharedId.end()
                    ? diffSceneMaterialOverrides(defIt->second, request.parameters)
                    : std::optional<scene::MaterialParameterOverrides>(
                          toFullSceneMaterialOverrides(request.parameters));
            static_cast<void>(active.scene.setSharedMaterialOverride(*sharedAssetKey, diff));
        }
    }

    const auto rollback = [&]() {
        if (createdNewId) {
            active.materialParamsById.erase(targetMatId);
            active.materialIdByNodeId[request.objectId] = currentMatId;
            active.isOverrideByNodeId[request.objectId] = prevIsOverride;
            active.nextMaterialId = prevNextId;
        } else if (erasedOldOverrideId) {
            active.materialParamsById.emplace(currentMatId, prevParams);
            active.materialIdByNodeId[request.objectId] = currentMatId;
            active.isOverrideByNodeId[request.objectId] = prevIsOverride;
        } else {
            active.materialParamsById[currentMatId] = prevParams;
            active.materialIdByNodeId[request.objectId] = currentMatId;
            active.isOverrideByNodeId[request.objectId] = prevIsOverride;
        }
        static_cast<void>(active.scene.setNodeMaterialOverride(request.objectId, prevNodeOverride));
        if (sharedAssetKey) {
            static_cast<void>(
                active.scene.setSharedMaterialOverride(*sharedAssetKey, prevSharedOverride));
        }
    };

    auto extracted = m_state->extractChanges(targetMatId);
    if (!extracted) {
        rollback();
        return std::unexpected(std::move(extracted.error()));
    }
    auto accepted = m_state->accept(std::move(*extracted), prepareRender);
    if (!accepted) {
        rollback();
        return std::unexpected(accepted.error());
    }
    ++m_state->revision;
    ++m_state->contentRevision;
    return *findNodeMaterial(request.objectId);
}

std::expected<SceneNodeDetails, StaticSceneError> StaticSceneSession::updateNodeLight(
    const LightEditRequest& request, const PrepareRender& prepareRender) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    auto& active = *m_state->active;
    if (request.sceneGeneration != m_state->sceneGeneration) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                active.source,
                "stale sceneGeneration in light edit request"});
    }
    const auto before = active.scene.findNode(request.objectId);
    if (!before) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                active.source,
                "unknown object ID " + std::to_string(request.objectId)});
    }
    if (before->light == request.light) {
        return *findSceneNode(request.objectId);
    }
    const auto prevLight = before->light;
    if (auto updated = active.scene.setNodeLight(request.objectId, request.light); !updated) {
        return std::unexpected(sceneError(std::move(updated.error())));
    }
    const auto rollback = [&]() {
        static_cast<void>(active.scene.setNodeLight(request.objectId, prevLight));
        if (auto batch = active.scene.prepareChanges(); batch) {
            static_cast<void>(active.scene.acknowledgeChanges(*batch));
        }
    };
    auto extracted = m_state->extractChanges();
    if (!extracted) {
        rollback();
        return std::unexpected(std::move(extracted.error()));
    }
    auto accepted = m_state->accept(std::move(*extracted), prepareRender);
    if (!accepted) {
        rollback();
        return std::unexpected(std::move(accepted.error()));
    }
    ++m_state->revision;
    ++m_state->contentRevision;
    ++m_state->outlineRevision;
    m_state->rebuildOutline();
    return *findSceneNode(request.objectId);
}

std::expected<SceneNodeDetails, StaticSceneError> StaticSceneSession::spawnLightNode(
    const scene::LocalLight& light,
    std::string name,
    const scene::Transform& localTransform,
    std::uint64_t parentId,
    const PrepareRender& prepareRender,
    SceneSubtreeSnapshot* undoSnapshot) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    auto& active = *m_state->active;
    scene::SceneNode node{};
    node.id = 0u;
    node.parentId = parentId;
    node.name = name.empty()
                    ? (light.kind == scene::LocalLightKind::Spot ? "Spot Light" : "Point Light")
                    : std::move(name);
    node.localTransform = localTransform;
    node.light = light;
    auto addedId = active.scene.addNode(std::move(node));
    if (!addedId) {
        return std::unexpected(sceneError(std::move(addedId.error())));
    }
    const std::uint64_t newId = *addedId;
    const auto rollback = [&]() { static_cast<void>(active.scene.removeNode(newId)); };
    auto extracted = m_state->extractChanges();
    if (!extracted) {
        rollback();
        return std::unexpected(std::move(extracted.error()));
    }
    std::optional<SceneSubtreeSnapshot> preparedUndo;
    if (undoSnapshot) {
        try {
            preparedUndo = captureSubtreeSnapshot(newId);
        } catch (...) {
            rollback();
            throw;
        }
        if (!preparedUndo) {
            rollback();
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Validate,
                    active.source,
                    "cannot prepare undo snapshot before scene publication"});
        }
    }
    auto accepted = m_state->accept(std::move(*extracted), prepareRender);
    if (!accepted) {
        rollback();
        return std::unexpected(std::move(accepted.error()));
    }
    if (undoSnapshot) {
        *undoSnapshot = std::move(*preparedUndo);
    }
    ++m_state->revision;
    ++m_state->contentRevision;
    ++m_state->outlineRevision;
    m_state->rebuildOutline();
    return *findSceneNode(newId);
}

std::expected<SceneNodeDetails, StaticSceneError> StaticSceneSession::spawnMeshNode(
    const std::filesystem::path& assetRef,
    std::string name,
    const scene::Transform& localTransform,
    std::uint64_t parentId,
    const PrepareRender& prepareRender,
    SceneSubtreeSnapshot* undoSnapshot) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active || !m_state->loader) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, assetRef, "there is no active scene"});
    }
    auto loaded = m_state->loader->loadSingleMesh(assetRef);
    if (!loaded) {
        return std::unexpected(std::move(loaded.error()));
    }

    auto& active = *m_state->active;
    scene::SceneNode node{};
    node.id = 0u;
    node.parentId = parentId;
    node.name = name.empty() ? assetRef.stem().string() : std::move(name);
    node.localTransform = localTransform;
    node.mesh = scene::MeshRenderer{assetRef, true, true, std::nullopt};
    auto addedId = active.scene.addNode(std::move(node));
    if (!addedId) {
        return std::unexpected(sceneError(std::move(addedId.error())));
    }
    const std::uint64_t newId = *addedId;

    const auto keyU8 = assetRef.generic_u8string();
    const std::string assetKeyUtf8(keyU8.begin(), keyU8.end());
    std::uint32_t sharedMatId = 0u;
    bool createdSharedMat = false;
    const std::uint32_t prevNextMatId = active.nextMaterialId;
    for (const auto& [matId, existingKey] : active.assetKeyBySharedMaterialId) {
        if (existingKey == assetKeyUtf8) {
            sharedMatId = matId;
            break;
        }
    }
    if (sharedMatId == 0u) {
        sharedMatId = active.nextMaterialId++;
        createdSharedMat = true;
        const MaterialParameters assetDefaults =
            materialParametersFromAsset(loaded->mesh->material);
        MaterialParameters resolvedShared = assetDefaults;
        if (const auto sharedOv = active.scene.findSharedMaterialOverride(assetKeyUtf8)) {
            resolvedShared = applySceneMaterialOverrides(resolvedShared, *sharedOv);
        }
        active.materialParamsById.emplace(sharedMatId, resolvedShared);
        active.assetKeyBySharedMaterialId.emplace(sharedMatId, assetKeyUtf8);
        active.assetDefaultParamsBySharedId.emplace(sharedMatId, assetDefaults);
    }

    active.meshByNodeId.emplace(newId, loaded->mesh);
    active.materialIdByNodeId.emplace(newId, sharedMatId);
    active.sharedMaterialIdByNodeId.emplace(newId, sharedMatId);
    active.isOverrideByNodeId.emplace(newId, false);
    const auto [versionIt, insertedVersion] = active.versions.try_emplace(keyU8, loaded->version);
    (void)versionIt;

    const auto rollback = [&]() {
        if (insertedVersion) {
            active.versions.erase(keyU8);
        }
        active.isOverrideByNodeId.erase(newId);
        active.sharedMaterialIdByNodeId.erase(newId);
        active.materialIdByNodeId.erase(newId);
        active.meshByNodeId.erase(newId);
        if (createdSharedMat) {
            active.assetDefaultParamsBySharedId.erase(sharedMatId);
            active.assetKeyBySharedMaterialId.erase(sharedMatId);
            active.materialParamsById.erase(sharedMatId);
            active.nextMaterialId = prevNextMatId;
        }
        static_cast<void>(active.scene.removeNode(newId));
    };

    auto extracted = m_state->extractChanges();
    if (!extracted) {
        rollback();
        return std::unexpected(std::move(extracted.error()));
    }
    std::optional<SceneSubtreeSnapshot> preparedUndo;
    if (undoSnapshot) {
        try {
            preparedUndo = captureSubtreeSnapshot(newId);
        } catch (...) {
            rollback();
            throw;
        }
        if (!preparedUndo) {
            rollback();
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Validate,
                    active.source,
                    "cannot prepare undo snapshot before scene publication"});
        }
    }
    auto accepted = m_state->accept(std::move(*extracted), prepareRender);
    if (!accepted) {
        rollback();
        return std::unexpected(std::move(accepted.error()));
    }
    if (undoSnapshot) {
        *undoSnapshot = std::move(*preparedUndo);
    }
    ++m_state->revision;
    ++m_state->contentRevision;
    ++m_state->outlineRevision;
    m_state->rebuildOutline();
    return *findSceneNode(newId);
}

std::expected<std::uint64_t, StaticSceneError>
StaticSceneSession::requestMeshPrefetch(const std::filesystem::path& assetRef) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active || !m_state->loader) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, assetRef, "there is no active scene"});
    }
    return m_state->loader->beginMeshPrefetch(assetRef, m_state->sceneGeneration);
}

std::expected<std::optional<SceneNodeDetails>, StaticSceneError>
StaticSceneSession::pollSpawnMeshNode(
    std::uint64_t prefetchId,
    std::string name,
    const scene::Transform& localTransform,
    std::uint64_t parentId,
    const PrepareRender& prepareRender,
    SceneSubtreeSnapshot* undoSnapshot) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active || !m_state->loader) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    auto polled = m_state->loader->pollMeshPrefetch(prefetchId, m_state->sceneGeneration);
    if (polled.state == detail::SceneAssetLoader::MeshPrefetchState::Pending) {
        return std::optional<SceneNodeDetails>{std::nullopt};
    }
    if (polled.state != detail::SceneAssetLoader::MeshPrefetchState::Ready || !polled.loaded) {
        return std::unexpected(
            polled.error ? std::move(*polled.error)
                         : StaticSceneError{
                               StaticSceneStage::Validate,
                               polled.reference,
                               "unknown or cancelled mesh prefetch request"});
    }

    const auto& assetRef = polled.reference;
    auto& active = *m_state->active;
    scene::SceneNode node{};
    node.id = 0u;
    node.parentId = parentId;
    node.name = name.empty() ? assetRef.stem().string() : std::move(name);
    node.localTransform = localTransform;
    node.mesh = scene::MeshRenderer{assetRef, true, true, std::nullopt};
    auto addedId = active.scene.addNode(std::move(node));
    if (!addedId) {
        return std::unexpected(sceneError(std::move(addedId.error())));
    }
    const std::uint64_t newId = *addedId;

    const auto keyU8 = assetRef.generic_u8string();
    const std::string assetKeyUtf8(keyU8.begin(), keyU8.end());
    std::uint32_t sharedMatId = 0u;
    bool createdSharedMat = false;
    const std::uint32_t prevNextMatId = active.nextMaterialId;
    for (const auto& [matId, existingKey] : active.assetKeyBySharedMaterialId) {
        if (existingKey == assetKeyUtf8) {
            sharedMatId = matId;
            break;
        }
    }
    if (sharedMatId == 0u) {
        sharedMatId = active.nextMaterialId++;
        createdSharedMat = true;
        const MaterialParameters assetDefaults =
            materialParametersFromAsset(polled.loaded->mesh->material);
        MaterialParameters resolvedShared = assetDefaults;
        if (const auto sharedOv = active.scene.findSharedMaterialOverride(assetKeyUtf8)) {
            resolvedShared = applySceneMaterialOverrides(resolvedShared, *sharedOv);
        }
        active.materialParamsById.emplace(sharedMatId, resolvedShared);
        active.assetKeyBySharedMaterialId.emplace(sharedMatId, assetKeyUtf8);
        active.assetDefaultParamsBySharedId.emplace(sharedMatId, assetDefaults);
    }

    active.meshByNodeId.emplace(newId, polled.loaded->mesh);
    active.materialIdByNodeId.emplace(newId, sharedMatId);
    active.sharedMaterialIdByNodeId.emplace(newId, sharedMatId);
    active.isOverrideByNodeId.emplace(newId, false);
    const auto [versionIt, insertedVersion] =
        active.versions.try_emplace(keyU8, polled.loaded->version);
    (void)versionIt;

    const auto rollback = [&]() {
        if (insertedVersion) {
            active.versions.erase(keyU8);
        }
        active.isOverrideByNodeId.erase(newId);
        active.sharedMaterialIdByNodeId.erase(newId);
        active.materialIdByNodeId.erase(newId);
        active.meshByNodeId.erase(newId);
        if (createdSharedMat) {
            active.assetDefaultParamsBySharedId.erase(sharedMatId);
            active.assetKeyBySharedMaterialId.erase(sharedMatId);
            active.materialParamsById.erase(sharedMatId);
            active.nextMaterialId = prevNextMatId;
        }
        static_cast<void>(active.scene.removeNode(newId));
    };

    auto extracted = m_state->extractChanges();
    if (!extracted) {
        rollback();
        return std::unexpected(std::move(extracted.error()));
    }
    std::optional<SceneSubtreeSnapshot> preparedUndo;
    if (undoSnapshot) {
        preparedUndo = captureSubtreeSnapshot(newId);
        if (!preparedUndo) {
            rollback();
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Validate,
                    active.source,
                    "cannot prepare undo snapshot before scene publication"});
        }
    }
    auto accepted = m_state->accept(std::move(*extracted), prepareRender);
    if (!accepted) {
        rollback();
        return std::unexpected(std::move(accepted.error()));
    }
    if (undoSnapshot) {
        *undoSnapshot = std::move(*preparedUndo);
    }
    ++m_state->revision;
    ++m_state->contentRevision;
    ++m_state->outlineRevision;
    m_state->rebuildOutline();
    return std::optional<SceneNodeDetails>{*findSceneNode(newId)};
}

void StaticSceneSession::cancelMeshPrefetch(std::uint64_t prefetchId) {
    if (m_state->loader) {
        m_state->loader->cancelMeshPrefetch(prefetchId);
    }
}

std::expected<SceneNodeDetails, StaticSceneError>
StaticSceneSession::renameNode(std::uint64_t id, std::string name) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    auto& active = *m_state->active;
    if (auto renamed = active.scene.setName(id, std::move(name)); !renamed) {
        return std::unexpected(sceneError(std::move(renamed.error())));
    }
    if (auto batch = active.scene.prepareChanges(); batch) {
        static_cast<void>(active.scene.acknowledgeChanges(*batch));
    }
    ++m_state->revision;
    ++m_state->contentRevision;
    ++m_state->outlineRevision;
    m_state->rebuildOutline();
    return *findSceneNode(id);
}

std::expected<SceneNodeDetails, StaticSceneError> StaticSceneSession::duplicateNode(
    std::uint64_t id, const PrepareRender& prepareRender, SceneSubtreeSnapshot* undoSnapshot) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    auto& active = *m_state->active;
    const auto src = active.scene.findNode(id);
    if (!src) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                active.source,
                "cannot duplicate unknown object ID " + std::to_string(id)});
    }

    scene::SceneNode copy = *src;
    copy.id = 0u;
    copy.localTransform.position[0] += 0.5F;
    if (!copy.name.empty()) {
        copy.name += " Copy";
    } else if (copy.mesh) {
        copy.name = copy.mesh->asset.stem().string() + " Copy";
    } else if (copy.light) {
        copy.name =
            (copy.light->kind == scene::LocalLightKind::Spot ? "Spot Light Copy"
                                                             : "Point Light Copy");
    } else {
        copy.name = "Node " + std::to_string(id) + " Copy";
    }

    auto addedId = active.scene.addNode(std::move(copy));
    if (!addedId) {
        return std::unexpected(sceneError(std::move(addedId.error())));
    }
    const std::uint64_t newId = *addedId;

    bool createdOverrideMat = false;
    std::uint32_t newMatId = 0u;
    const std::uint32_t prevNextMatId = active.nextMaterialId;
    if (src->mesh) {
        const auto meshIt = active.meshByNodeId.find(id);
        const auto matIt = active.materialIdByNodeId.find(id);
        const auto sharedIt = active.sharedMaterialIdByNodeId.find(id);
        if (meshIt == active.meshByNodeId.end() || matIt == active.materialIdByNodeId.end() ||
            sharedIt == active.sharedMaterialIdByNodeId.end()) {
            static_cast<void>(active.scene.removeNode(newId));
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Asset,
                    active.source,
                    "source node has incomplete mesh/material bindings"});
        }
        const bool srcIsOverride =
            active.isOverrideByNodeId.contains(id) && active.isOverrideByNodeId.at(id);
        if (srcIsOverride) {
            newMatId = active.nextMaterialId++;
            createdOverrideMat = true;
            active.materialParamsById.emplace(
                newMatId, active.materialParamsById.at(matIt->second));
        } else {
            newMatId = matIt->second;
        }
        active.meshByNodeId.emplace(newId, meshIt->second);
        active.materialIdByNodeId.emplace(newId, newMatId);
        active.sharedMaterialIdByNodeId.emplace(newId, sharedIt->second);
        active.isOverrideByNodeId.emplace(newId, srcIsOverride);
    }

    const auto rollback = [&]() {
        active.isOverrideByNodeId.erase(newId);
        active.sharedMaterialIdByNodeId.erase(newId);
        active.materialIdByNodeId.erase(newId);
        active.meshByNodeId.erase(newId);
        if (createdOverrideMat) {
            active.materialParamsById.erase(newMatId);
            active.nextMaterialId = prevNextMatId;
        }
        static_cast<void>(active.scene.removeNode(newId));
    };

    auto extracted = m_state->extractChanges();
    if (!extracted) {
        rollback();
        return std::unexpected(std::move(extracted.error()));
    }
    std::optional<SceneSubtreeSnapshot> preparedUndo;
    if (undoSnapshot) {
        try {
            preparedUndo = captureSubtreeSnapshot(newId);
        } catch (...) {
            rollback();
            throw;
        }
        if (!preparedUndo) {
            rollback();
            return std::unexpected(
                StaticSceneError{
                    StaticSceneStage::Validate,
                    active.source,
                    "cannot prepare undo snapshot before scene publication"});
        }
    }
    auto accepted = m_state->accept(std::move(*extracted), prepareRender);
    if (!accepted) {
        rollback();
        return std::unexpected(std::move(accepted.error()));
    }
    if (undoSnapshot) {
        *undoSnapshot = std::move(*preparedUndo);
    }
    ++m_state->revision;
    ++m_state->contentRevision;
    ++m_state->outlineRevision;
    m_state->rebuildOutline();
    return *findSceneNode(newId);
}

std::expected<void, StaticSceneError>
StaticSceneSession::removeNode(std::uint64_t id, const PrepareRender& prepareRender) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    auto& active = *m_state->active;
    if (!active.scene.findNode(id)) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                active.source,
                "cannot remove unknown object ID " + std::to_string(id)});
    }

    // Collect subtree in post-order (children before parent) so StaticScene::removeNode succeeds.
    std::vector<std::uint64_t> postOrder;
    std::vector<std::pair<std::uint64_t, bool>> stack;
    stack.emplace_back(id, false);
    while (!stack.empty()) {
        const auto [cur, expanded] = stack.back();
        stack.pop_back();
        if (expanded) {
            postOrder.push_back(cur);
            continue;
        }
        stack.emplace_back(cur, true);
        for (const auto childId : active.scene.childrenOf(cur)) {
            stack.emplace_back(childId, false);
        }
    }

    std::unordered_set<std::uint64_t> removingSet(postOrder.begin(), postOrder.end());
    auto candidate = std::make_shared<render::StaticRenderInput>(*active.input);
    render::StaticSceneDelta delta{};
    std::erase_if(candidate->draws, [&](const render::StaticDraw& d) {
        if (removingSet.contains(d.objectId)) {
            delta.removed.push_back(d.objectId);
            return true;
        }
        return false;
    });
    const std::size_t lightsBefore = candidate->localLights.size();
    std::erase_if(candidate->localLights, [&](const render::LocalLight& l) {
        return removingSet.contains(l.objectId);
    });
    if (candidate->localLights.size() != lightsBefore) {
        delta.localLights = candidate->localLights;
    }

    if (!delta.removed.empty() || delta.localLights.has_value()) {
        if (auto prepared = m_state->callPrepare(*candidate, prepareRender, &delta); !prepared) {
            return std::unexpected(std::move(prepared.error()));
        }
    }

    for (const auto nid : postOrder) {
        const auto matIt = active.materialIdByNodeId.find(nid);
        const auto sharedIt = active.sharedMaterialIdByNodeId.find(nid);
        const std::uint32_t oldMatId =
            (matIt != active.materialIdByNodeId.end()) ? matIt->second : 0u;
        const std::uint32_t oldSharedId =
            (sharedIt != active.sharedMaterialIdByNodeId.end()) ? sharedIt->second : 0u;

        static_cast<void>(active.scene.removeNode(nid));
        active.meshByNodeId.erase(nid);
        active.materialIdByNodeId.erase(nid);
        active.sharedMaterialIdByNodeId.erase(nid);
        active.isOverrideByNodeId.erase(nid);

        if (oldMatId != 0u && oldMatId != oldSharedId) {
            bool stillUsed = false;
            for (const auto& [otherNode, assignedMat] : active.materialIdByNodeId) {
                (void)otherNode;
                if (assignedMat == oldMatId) {
                    stillUsed = true;
                    break;
                }
            }
            if (!stillUsed) {
                active.materialParamsById.erase(oldMatId);
            }
        }
    }
    if (auto batch = active.scene.prepareChanges(); batch) {
        static_cast<void>(active.scene.acknowledgeChanges(*batch));
    }
    std::unordered_set<std::u8string> liveAssetKeys;
    for (const auto& remainingNode : active.scene.nodes()) {
        if (remainingNode.mesh.has_value()) {
            liveAssetKeys.insert(remainingNode.mesh->asset.generic_u8string());
        }
    }
    std::erase_if(active.versions, [&](const auto& entry) {
        return !liveAssetKeys.contains(entry.first);
    });
    active.input = std::move(candidate);
    ++m_state->revision;
    ++m_state->contentRevision;
    ++m_state->outlineRevision;
    m_state->rebuildOutline();
    return {};
}

std::optional<SceneSubtreeSnapshot>
StaticSceneSession::captureSubtreeSnapshot(std::uint64_t rootId) const {
    if (!m_state->active) {
        return std::nullopt;
    }
    const auto& active = *m_state->active;
    if (!active.scene.findNode(rootId)) {
        return std::nullopt;
    }
    SceneSubtreeSnapshot snap{};
    snap.sceneGeneration = m_state->sceneGeneration;
    snap.rootId = rootId;
    std::vector<std::uint64_t> queue;
    queue.push_back(rootId);
    for (std::size_t idx = 0u; idx < queue.size(); ++idx) {
        const std::uint64_t nid = queue[idx];
        if (const auto node = active.scene.findNode(nid)) {
            snap.nodes.push_back(*node);
            for (const auto childId : active.scene.childrenOf(nid)) {
                queue.push_back(childId);
            }
        }
    }
    return snap;
}

std::expected<SceneNodeDetails, StaticSceneError> StaticSceneSession::restoreSubtreeSnapshot(
    const SceneSubtreeSnapshot& snapshot, const PrepareRender& prepareRender) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active || !m_state->loader) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    if (snapshot.nodes.empty() || snapshot.rootId == 0u) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "subtree snapshot is empty"});
    }
    auto& active = *m_state->active;

    // Pre-load all referenced meshes before mutating scene state.
    std::vector<std::optional<detail::SceneAssetLoader::LoadedMesh>> loadedMeshes(
        snapshot.nodes.size());
    for (std::size_t i = 0u; i < snapshot.nodes.size(); ++i) {
        if (snapshot.nodes[i].mesh) {
            auto loaded = m_state->loader->loadSingleMesh(snapshot.nodes[i].mesh->asset);
            if (!loaded) {
                return std::unexpected(std::move(loaded.error()));
            }
            loadedMeshes[i] = std::move(*loaded);
        }
    }

    std::vector<std::uint64_t> addedIds;
    std::vector<std::uint32_t> createdSharedMatIds;
    std::vector<std::uint32_t> createdOverrideMatIds;
    const std::uint32_t prevNextMatId = active.nextMaterialId;
    std::vector<std::u8string> addedVersionKeys;

    const auto rollback = [&]() {
        for (const auto& key : addedVersionKeys) {
            active.versions.erase(key);
        }
        for (auto it = addedIds.rbegin(); it != addedIds.rend(); ++it) {
            const std::uint64_t nid = *it;
            active.isOverrideByNodeId.erase(nid);
            active.sharedMaterialIdByNodeId.erase(nid);
            active.materialIdByNodeId.erase(nid);
            active.meshByNodeId.erase(nid);
            static_cast<void>(active.scene.removeNode(nid));
        }
        for (const auto mid : createdOverrideMatIds) {
            active.materialParamsById.erase(mid);
        }
        for (const auto smid : createdSharedMatIds) {
            active.assetDefaultParamsBySharedId.erase(smid);
            active.assetKeyBySharedMaterialId.erase(smid);
            active.materialParamsById.erase(smid);
        }
        active.nextMaterialId = prevNextMatId;
    };

    for (std::size_t i = 0u; i < snapshot.nodes.size(); ++i) {
        const auto& node = snapshot.nodes[i];
        auto added = active.scene.addNode(node);
        if (!added) {
            rollback();
            return std::unexpected(sceneError(std::move(added.error())));
        }
        const std::uint64_t nid = *added;
        addedIds.push_back(nid);

        if (node.mesh && loadedMeshes[i]) {
            const auto keyU8 = node.mesh->asset.generic_u8string();
            const std::string assetKeyUtf8(keyU8.begin(), keyU8.end());
            std::uint32_t sharedMatId = 0u;
            for (const auto& [matId, existingKey] : active.assetKeyBySharedMaterialId) {
                if (existingKey == assetKeyUtf8) {
                    sharedMatId = matId;
                    break;
                }
            }
            if (sharedMatId == 0u) {
                sharedMatId = active.nextMaterialId++;
                createdSharedMatIds.push_back(sharedMatId);
                const MaterialParameters assetDefaults =
                    materialParametersFromAsset(loadedMeshes[i]->mesh->material);
                MaterialParameters resolvedShared = assetDefaults;
                if (const auto sharedOv = active.scene.findSharedMaterialOverride(assetKeyUtf8)) {
                    resolvedShared = applySceneMaterialOverrides(resolvedShared, *sharedOv);
                }
                active.materialParamsById.emplace(sharedMatId, resolvedShared);
                active.assetKeyBySharedMaterialId.emplace(sharedMatId, assetKeyUtf8);
                active.assetDefaultParamsBySharedId.emplace(sharedMatId, assetDefaults);
            }

            std::uint32_t assignedMatId = sharedMatId;
            bool isOverride = false;
            if (node.mesh->materialOverride && !node.mesh->materialOverride->empty()) {
                assignedMatId = active.nextMaterialId++;
                createdOverrideMatIds.push_back(assignedMatId);
                const MaterialParameters baseParams = active.materialParamsById.at(sharedMatId);
                active.materialParamsById.emplace(
                    assignedMatId,
                    applySceneMaterialOverrides(baseParams, *node.mesh->materialOverride));
                isOverride = true;
            }

            active.meshByNodeId.emplace(nid, loadedMeshes[i]->mesh);
            active.materialIdByNodeId.emplace(nid, assignedMatId);
            active.sharedMaterialIdByNodeId.emplace(nid, sharedMatId);
            active.isOverrideByNodeId.emplace(nid, isOverride);
            if (active.versions.try_emplace(keyU8, loadedMeshes[i]->version).second) {
                addedVersionKeys.push_back(keyU8);
            }
        }
    }

    auto extracted = m_state->extractChanges();
    if (!extracted) {
        rollback();
        return std::unexpected(std::move(extracted.error()));
    }
    auto accepted = m_state->accept(std::move(*extracted), prepareRender);
    if (!accepted) {
        rollback();
        return std::unexpected(std::move(accepted.error()));
    }
    ++m_state->revision;
    ++m_state->contentRevision;
    ++m_state->outlineRevision;
    m_state->rebuildOutline();
    return *findSceneNode(snapshot.rootId);
}

std::expected<DirectionalLightWriteOutcome, StaticSceneError>
StaticSceneSession::applyDirectionalLight(
    const scene::DirectionalLight& light,
    std::optional<std::uint64_t> expectedGeneration,
    std::optional<std::uint64_t> expectedContentRevision) {
    if (m_state->publishing) {
        return std::unexpected(m_state->busyError());
    }
    if (!m_state->active) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    if (expectedGeneration.has_value() && *expectedGeneration != m_state->sceneGeneration) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                m_state->active->source,
                "directional light edit targets stale scene generation " +
                    std::to_string(*expectedGeneration) + " (current " +
                    std::to_string(m_state->sceneGeneration) + ")"});
    }
    if (expectedContentRevision.has_value() &&
        *expectedContentRevision != m_state->contentRevision) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                m_state->active->source,
                "directional light edit targets stale content revision " +
                    std::to_string(*expectedContentRevision) + " (current " +
                    std::to_string(m_state->contentRevision) + ")"});
    }

    const auto finiteVec = [](const std::array<float, 3>& v) noexcept {
        return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
    };
    if (!finiteVec(light.direction) || !finiteVec(light.color) || !std::isfinite(light.intensity)) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                m_state->active->source,
                "directional light contains NaN/Inf"});
    }
    const float lenSq = light.direction[0] * light.direction[0] +
                        light.direction[1] * light.direction[1] +
                        light.direction[2] * light.direction[2];
    if (lenSq < 1e-8F) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                m_state->active->source,
                "directional light direction cannot be zero"});
    }
    if (light.color[0] < 0.F || light.color[1] < 0.F || light.color[2] < 0.F ||
        light.intensity < 0.F) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                m_state->active->source,
                "directional light color and intensity must be non-negative"});
    }

#if defined(AR_ENABLE_TEST_HOOKS)
    if (const char* forced =
            gFailNextDirectionalLightWriteMessage.exchange(nullptr, std::memory_order_acq_rel);
        forced != nullptr) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Save, m_state->active->source, forced});
    }
#endif

    const auto previous = m_state->active->scene.directionalLight();
    if (previous.has_value() && *previous == light) {
        return DirectionalLightWriteOutcome::Unchanged;
    }
    // Prepare candidate input snapshot BEFORE mutating authoritative scene so allocation failure
    // cannot split scene, input snapshot, and contentRevision.
    std::shared_ptr<render::StaticRenderInput> candidateInput;
    if (m_state->active->input != nullptr) {
        candidateInput = std::make_shared<render::StaticRenderInput>(*m_state->active->input);
        candidateInput->directionalLight = render::DirectionalLight{
            light.direction, light.color, light.intensity, light.castShadows};
    }
    if (auto ok = m_state->active->scene.setDirectionalLight(light); !ok) {
        return std::unexpected(sceneError(std::move(ok.error())));
    }
    if (candidateInput != nullptr) {
        m_state->active->input = std::move(candidateInput);
    }
    ++m_state->contentRevision;
    return DirectionalLightWriteOutcome::Updated;
}

std::expected<void, StaticSceneError>
StaticSceneSession::setDirectionalLight(const scene::DirectionalLight& light) {
    auto res = applyDirectionalLight(light);
    if (!res) {
        return std::unexpected(std::move(res.error()));
    }
    return {};
}

} // namespace ar::runtime
