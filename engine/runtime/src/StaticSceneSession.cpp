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

} // namespace

struct StaticSceneSession::State {
    struct Active {
        scene::StaticScene scene;
        std::filesystem::path source;
        std::unordered_map<std::uint64_t, std::shared_ptr<const assets::StaticMesh>> meshByNodeId;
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
    mutable SceneOutline cachedOutline{};
    mutable std::uint64_t outlineBuildCount = 0u;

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
            input.draws.push_back({node.id, *world, std::move(mesh), node.mesh->castShadows});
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
    std::unordered_map<std::uint64_t, std::shared_ptr<const assets::StaticMesh>> meshByNodeId;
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
        if (const auto cached = loadedMeshes.find(assetKey); cached != loadedMeshes.end()) {
            mesh = cached->second;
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
            loadedMeshes.emplace(assetKey, mesh);
        }
        meshByNodeId.emplace(node.id, mesh);
        if (node.mesh->visible) {
            input.draws.push_back({node.id, *world, std::move(mesh), node.mesh->castShadows});
        }
    }
    auto ready = std::make_unique<State::Active>(State::Active{
        std::move(*candidate),
        source,
        std::move(meshByNodeId),
        std::make_shared<const render::StaticRenderInput>(std::move(input))});
    if (prepareRender) {
        if (auto prepared = prepareRender(*ready->input); !prepared) {
            return prepared;
        }
    }
    m_state->active = std::move(ready);
    ++m_state->sceneGeneration;
    m_state->revision = 1u;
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
    if (!m_state->active) {
        if (m_state->cachedOutline.sceneGeneration != 0u || m_state->cachedOutline.revision != 0u ||
            !m_state->cachedOutline.nodes.empty()) {
            m_state->cachedOutline = SceneOutline{};
        }
        return m_state->cachedOutline;
    }
    if (m_state->cachedOutline.sceneGeneration == m_state->sceneGeneration &&
        m_state->cachedOutline.revision == m_state->revision) {
        return m_state->cachedOutline;
    }
    AR_PROFILE_SCOPE_N("Editor.SceneOutline");
    SceneOutline rebuilt{};
    rebuilt.sceneGeneration = m_state->sceneGeneration;
    rebuilt.revision = m_state->revision;
    const auto allNodes = m_state->active->scene.nodes();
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
    m_state->cachedOutline = std::move(rebuilt);
    ++m_state->outlineBuildCount;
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
    return {};
}

} // namespace ar::runtime
