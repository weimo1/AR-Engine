#include "runtime/StaticSceneSession.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <utility>

#include "assets/StaticAssetCache.h"
#include "core/Profile.h"
#include "scene/StaticScene.h"

namespace ar::runtime {
namespace {

StaticSceneError sceneError(scene::FileError error) {
    using enum scene::FileStage;
    StaticSceneStage stage = StaticSceneStage::Validate;
    switch (error.stage) {
    case Read:
        stage = StaticSceneStage::Read;
        break;
    case Parse:
        stage = StaticSceneStage::Parse;
        break;
    case Validate:
        break;
    case Save:
        stage = StaticSceneStage::Save;
        break;
    }
    return {stage, std::move(error.source), std::move(error.message)};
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
        mat.uvScaleOffset};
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
        params.uvScaleOffset};
}

std::optional<std::string> validateMaterialParameters(const MaterialParameters& params) {
    const auto finite = [](float v) { return std::isfinite(v); };
    if (!std::ranges::all_of(params.baseColorFactor, finite) ||
        !std::ranges::all_of(params.emissiveFactor, finite) ||
        !std::ranges::all_of(params.uvScaleOffset, finite) || !finite(params.metallicFactor) ||
        !finite(params.roughnessFactor) || !finite(params.normalScale) ||
        !finite(params.occlusionStrength)) {
        return "material parameters contain non-finite values";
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

} // namespace

struct StaticSceneSession::State {
    struct Active {
        scene::StaticScene scene;
        std::filesystem::path source;
        std::unordered_map<std::uint64_t, std::shared_ptr<const assets::StaticMesh>> meshByNodeId;
        std::unordered_map<std::uint32_t, MaterialParameters> materialParamsById;
        std::unordered_map<std::uint64_t, std::uint32_t> materialIdByNodeId;
        std::unordered_map<std::uint64_t, bool> isOverrideByNodeId;
        std::uint32_t nextMaterialId = 1u;
        std::shared_ptr<const render::StaticRenderInput> input;
    };

    State(std::filesystem::path assetRoot, bool opaqueMaterials)
        : assets(
              std::move(assetRoot),
              opaqueMaterials ? assets::StaticMaterialMode::Opaque
                              : assets::StaticMaterialMode::BaseColorOnly) {}

    assets::StaticAssetCache assets;
    std::unique_ptr<Active> active;
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t revision = 0u;
    std::uint64_t outlineRevision = 0u;
    SceneOutline cachedOutline{};
    std::uint64_t outlineBuildCount = 0u;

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
            rebuilt.nodes.push_back(
                SceneOutlineNode{
                    node.id,
                    node.parentId,
                    node.name,
                    node.mesh.has_value(),
                    node.mesh ? node.mesh->visible : true,
                    node.mesh ? node.mesh->castShadows : false});
        }
        cachedOutline = std::move(rebuilt);
        ++outlineBuildCount;
    }

    std::expected<std::shared_ptr<const render::StaticRenderInput>, StaticSceneError>
    extractFromActive(const scene::StaticScene& targetScene, const std::filesystem::path& source) {
        const auto camera = targetScene.camera();
        render::StaticRenderInput input{
            {camera.position,
             camera.orientation,
             camera.verticalFovRadians,
             camera.nearPlane,
             camera.farPlane},
            {},
            std::nullopt};
        if (const auto light = targetScene.directionalLight()) {
            input.directionalLight = render::DirectionalLight{
                light->direction, light->color, light->intensity, light->castShadows};
        }
        const auto allNodes = targetScene.nodes();
        input.draws.reserve(allNodes.size());
        for (const auto& node : allNodes) {
            if (!node.mesh.has_value() || !node.mesh->visible) {
                continue;
            }
            const auto world = targetScene.worldMatrix(node.id);
            if (!world) {
                return std::unexpected(sceneError(world.error()));
            }
            std::shared_ptr<const assets::StaticMesh> mesh;
            if (active != nullptr) {
                if (const auto it = active->meshByNodeId.find(node.id);
                    it != active->meshByNodeId.end()) {
                    mesh = it->second;
                }
            }
            if (!mesh) {
                auto loaded = assets.load(node.mesh->asset);
                if (!loaded) {
                    return std::unexpected(
                        StaticSceneError{
                            StaticSceneStage::Asset,
                            loaded.error().source,
                            "object " + std::to_string(node.id) + ": " + loaded.error().message});
                }
                mesh = std::move(*loaded);
            }
            std::uint32_t matId = 0u;
            std::optional<render::MaterialOverride> matOverride;
            if (active != nullptr) {
                if (const auto matIt = active->materialIdByNodeId.find(node.id);
                    matIt != active->materialIdByNodeId.end()) {
                    matId = matIt->second;
                    if (const auto paramIt = active->materialParamsById.find(matId);
                        paramIt != active->materialParamsById.end()) {
                        matOverride = toMaterialOverride(paramIt->second);
                    }
                }
            }
            input.draws.push_back(
                render::StaticDraw{
                    node.id, *world, std::move(mesh), node.mesh->castShadows, matId, matOverride});
        }
        (void)source;
        return std::make_shared<const render::StaticRenderInput>(std::move(input));
    }
};

StaticSceneSession::StaticSceneSession(std::filesystem::path assetRoot, bool opaqueMaterials)
    : m_state(std::make_unique<State>(std::move(assetRoot), opaqueMaterials)) {}
StaticSceneSession::~StaticSceneSession() = default;

std::expected<void, StaticSceneError>
StaticSceneSession::open(const std::filesystem::path& source, const PrepareRender& prepareRender) {
    auto candidate = scene::StaticScene::load(source);
    if (!candidate) {
        return std::unexpected(sceneError(std::move(candidate.error())));
    }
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
    std::unordered_map<std::uint64_t, bool> isOverrideByNodeId;
    std::uint32_t nextMaterialId = 1u;
    for (const auto& node : allNodes) {
        if (!node.mesh.has_value()) {
            continue;
        }
        const auto world = candidate->worldMatrix(node.id);
        if (!world) {
            return std::unexpected(sceneError(world.error()));
        }
        const auto assetKey = node.mesh->asset.generic_u8string();
        std::shared_ptr<const assets::StaticMesh> mesh;
        std::uint32_t materialId = 0u;
        if (const auto cached = loadedMeshes.find(assetKey); cached != loadedMeshes.end()) {
            mesh = cached->second;
            materialId = materialIdByAsset.at(assetKey);
        } else {
            auto loaded = m_state->assets.load(node.mesh->asset);
            if (!loaded) {
                return std::unexpected(
                    StaticSceneError{
                        StaticSceneStage::Asset,
                        loaded.error().source,
                        "object " + std::to_string(node.id) + ": " + loaded.error().message});
            }
            mesh = std::move(*loaded);
            materialId = nextMaterialId++;
            loadedMeshes.emplace(assetKey, mesh);
            materialIdByAsset.emplace(assetKey, materialId);
            materialParamsById.emplace(materialId, materialParametersFromAsset(mesh->material));
        }
        meshByNodeId.emplace(node.id, mesh);
        materialIdByNodeId.emplace(node.id, materialId);
        isOverrideByNodeId.emplace(node.id, false);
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
        std::move(isOverrideByNodeId),
        nextMaterialId,
        std::make_shared<const render::StaticRenderInput>(std::move(input))});
    if (prepareRender) {
        if (auto prepared = prepareRender(*ready->input); !prepared) {
            return prepared;
        }
    }
    m_state->active = std::move(ready);
    ++m_state->sceneGeneration;
    m_state->revision = 1u;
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
    details.id = found->id;
    details.parentId = found->parentId;
    details.name = found->name;
    details.position = found->localTransform.position;
    details.rotation = found->localTransform.rotation;
    details.scale = found->localTransform.scale;
    if (found->mesh) {
        details.hasMesh = true;
        const auto utf8Asset = found->mesh->asset.generic_u8string();
        details.meshAsset.assign(utf8Asset.begin(), utf8Asset.end());
        details.visible = found->mesh->visible;
        details.castShadows = found->mesh->castShadows;
    }
    return details;
}

std::expected<void, StaticSceneError> StaticSceneSession::setNodeTransform(
    std::uint64_t id, const scene::Transform& localTransform, const PrepareRender& prepareRender) {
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
    auto extracted = m_state->extractFromActive(m_state->active->scene, m_state->active->source);
    if (!extracted) {
        static_cast<void>(m_state->active->scene.setLocalTransform(id, previous->localTransform));
        return std::unexpected(std::move(extracted.error()));
    }
    if (prepareRender) {
        if (auto prepared = prepareRender(**extracted); !prepared) {
            static_cast<void>(
                m_state->active->scene.setLocalTransform(id, previous->localTransform));
            return prepared;
        }
    }
    m_state->active->input = std::move(*extracted);
    ++m_state->revision;
    return {};
}

std::expected<void, StaticSceneError> StaticSceneSession::setNodeParent(
    std::uint64_t id,
    std::uint64_t newParentId,
    scene::ReparentMode mode,
    const PrepareRender& prepareRender) {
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
    auto extracted = m_state->extractFromActive(m_state->active->scene, m_state->active->source);
    if (!extracted) {
        static_cast<void>(m_state->active->scene.setParent(
            id, previous->parentId, scene::ReparentMode::KeepLocal));
        static_cast<void>(m_state->active->scene.setLocalTransform(id, previous->localTransform));
        return std::unexpected(std::move(extracted.error()));
    }
    if (prepareRender) {
        if (auto prepared = prepareRender(**extracted); !prepared) {
            static_cast<void>(m_state->active->scene.setParent(
                id, previous->parentId, scene::ReparentMode::KeepLocal));
            static_cast<void>(
                m_state->active->scene.setLocalTransform(id, previous->localTransform));
            return prepared;
        }
    }
    m_state->active->input = std::move(*extracted);
    ++m_state->revision;
    ++m_state->outlineRevision;
    m_state->rebuildOutline();
    return {};
}

std::expected<void, StaticSceneError> StaticSceneSession::setNodeVisibility(
    std::uint64_t id, bool visible, bool castShadows, const PrepareRender& prepareRender) {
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
    auto extracted = m_state->extractFromActive(m_state->active->scene, m_state->active->source);
    if (!extracted) {
        static_cast<void>(m_state->active->scene.setMeshVisibility(
            id, previous->mesh->visible, previous->mesh->castShadows));
        return std::unexpected(std::move(extracted.error()));
    }
    if (prepareRender) {
        if (auto prepared = prepareRender(**extracted); !prepared) {
            static_cast<void>(m_state->active->scene.setMeshVisibility(
                id, previous->mesh->visible, previous->mesh->castShadows));
            return prepared;
        }
    }
    m_state->active->input = std::move(*extracted);
    ++m_state->revision;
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
    if (const auto err = validateMaterialParameters(request.parameters); err.has_value()) {
        return std::unexpected(StaticSceneError{StaticSceneStage::Validate, active.source, *err});
    }

    const MaterialParameters prevParams = active.materialParamsById.at(currentMatId);
    const bool prevIsOverride = active.isOverrideByNodeId[request.objectId];
    const std::uint32_t prevNextId = active.nextMaterialId;
    std::uint32_t targetMatId = currentMatId;
    bool createdNewId = false;

    if (request.scope == MaterialEditScope::InstanceOverride) {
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
    } else {
        active.materialParamsById[currentMatId] = request.parameters;
    }

    const auto rollback = [&]() {
        if (createdNewId) {
            active.materialParamsById.erase(targetMatId);
            active.materialIdByNodeId[request.objectId] = currentMatId;
            active.isOverrideByNodeId[request.objectId] = prevIsOverride;
            active.nextMaterialId = prevNextId;
        } else {
            active.materialParamsById[currentMatId] = prevParams;
        }
    };

    auto extracted = m_state->extractFromActive(active.scene, active.source);
    if (!extracted) {
        rollback();
        return std::unexpected(std::move(extracted.error()));
    }
    if (prepareRender) {
        if (auto prepared = prepareRender(**extracted); !prepared) {
            rollback();
            return std::unexpected(std::move(prepared.error()));
        }
    }
    active.input = std::move(*extracted);
    ++m_state->revision;
    return *findNodeMaterial(request.objectId);
}

} // namespace ar::runtime
