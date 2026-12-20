#include "scene/SceneEditTransaction.h"

#include <unordered_set>
#include <utility>
#include <vector>

namespace ar::runtime {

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
    auto tx = State::EditTransaction::begin(*m_state);
    if (!tx) {
        return std::unexpected(std::move(tx.error()));
    }
    auto& active = tx->active();
    const auto previous = active.scene.findNode(id);
    if (!previous) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, active.source, "unknown object ID"});
    }
    if (auto updated = active.scene.setLocalTransform(id, localTransform); !updated) {
        return std::unexpected(detail::sceneError(std::move(updated.error())));
    }
    tx->onRollback([&active, id, prev = previous->localTransform]() noexcept {
        static_cast<void>(active.scene.setLocalTransform(id, prev));
    });
    auto published = tx->publish(prepareRender);
    if (!published) {
        return std::unexpected(std::move(published.error()));
    }
    return {};
}

std::expected<void, StaticSceneError> StaticSceneSession::setNodeParent(
    std::uint64_t id,
    std::uint64_t newParentId,
    scene::ReparentMode mode,
    const PrepareRender& prepareRender,
    std::optional<scene::Transform> localTransform) {
    auto tx = State::EditTransaction::begin(*m_state);
    if (!tx) {
        return std::unexpected(std::move(tx.error()));
    }
    auto& active = tx->active();
    const auto previous = active.scene.findNode(id);
    if (!previous) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, active.source, "unknown object ID"});
    }
    if (auto updated = active.scene.setParent(id, newParentId, mode); !updated) {
        return std::unexpected(detail::sceneError(std::move(updated.error())));
    }
    tx->onRollback([&active,
                    id,
                    prevParent = previous->parentId,
                    prevLocal = previous->localTransform]() noexcept {
        static_cast<void>(active.scene.setParent(id, prevParent, scene::ReparentMode::KeepLocal));
        static_cast<void>(active.scene.setLocalTransform(id, prevLocal));
    });
    if (localTransform) {
        if (auto updated = active.scene.setLocalTransform(id, *localTransform); !updated) {
            return std::unexpected(detail::sceneError(std::move(updated.error())));
        }
    }
    auto published = tx->publish(prepareRender, {.rebuildOutline = true});
    if (!published) {
        return std::unexpected(std::move(published.error()));
    }
    return {};
}

std::expected<void, StaticSceneError> StaticSceneSession::setNodeVisibility(
    std::uint64_t id, bool visible, bool castShadows, const PrepareRender& prepareRender) {
    auto tx = State::EditTransaction::begin(*m_state);
    if (!tx) {
        return std::unexpected(std::move(tx.error()));
    }
    auto& active = tx->active();
    const auto previous = active.scene.findNode(id);
    if (!previous || !previous->mesh.has_value()) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate,
                active.source,
                "object does not exist or has no MeshRenderer"});
    }
    if (auto updated = active.scene.setMeshVisibility(id, visible, castShadows); !updated) {
        return std::unexpected(detail::sceneError(std::move(updated.error())));
    }
    tx->onRollback([&active,
                    id,
                    prevVis = previous->mesh->visible,
                    prevShadow = previous->mesh->castShadows]() noexcept {
        static_cast<void>(active.scene.setMeshVisibility(id, prevVis, prevShadow));
    });
    auto published = tx->publish(prepareRender, {.rebuildOutline = true});
    if (!published) {
        return std::unexpected(std::move(published.error()));
    }
    return {};
}

// Synchronous tools and asynchronous editor commands share one publication and undo boundary.
std::expected<SceneNodeDetails, StaticSceneError> StaticSceneSession::State::publishMesh(
    StaticSceneSession& session,
    const detail::SceneAssetLoader::LoadedMesh& loaded,
    const std::filesystem::path& assetRef,
    std::string name,
    const scene::Transform& localTransform,
    std::uint64_t parentId,
    const PrepareRender& prepareRender,
    SceneSubtreeSnapshot* undoSnapshot) {
    auto tx = State::EditTransaction::begin(*session.m_state);
    if (!tx) {
        return std::unexpected(std::move(tx.error()));
    }
    auto& sceneData = tx->active();
    scene::SceneNode node{};
    node.id = 0u;
    node.parentId = parentId;
    if (name.empty()) {
        const auto stem = assetRef.stem().u8string();
        name.assign(stem.begin(), stem.end());
    }
    node.name = std::move(name);
    node.localTransform = localTransform;
    node.mesh = scene::MeshRenderer{assetRef, true, true, std::nullopt};
    auto addedId = sceneData.scene.addNode(std::move(node));
    if (!addedId) {
        return std::unexpected(detail::sceneError(std::move(addedId.error())));
    }
    const std::uint64_t newId = *addedId;

    const auto keyU8 = assetRef.generic_u8string();
    const std::string assetKeyUtf8(keyU8.begin(), keyU8.end());
    std::uint32_t sharedMatId = 0u;
    bool createdSharedMat = false;
    const std::uint32_t prevNextMatId = sceneData.nextMaterialId;
    for (const auto& [matId, existingKey] : sceneData.assetKeyBySharedMaterialId) {
        if (existingKey == assetKeyUtf8) {
            sharedMatId = matId;
            break;
        }
    }
    if (sharedMatId == 0u) {
        sharedMatId = sceneData.nextMaterialId++;
        createdSharedMat = true;
        const MaterialParameters assetDefaults =
            detail::materialParametersFromAsset(loaded.mesh->material);
        MaterialParameters resolvedShared = assetDefaults;
        if (const auto sharedOv = sceneData.scene.findSharedMaterialOverride(assetKeyUtf8)) {
            resolvedShared = detail::applySceneMaterialOverrides(resolvedShared, *sharedOv);
        }
        sceneData.materialParamsById.emplace(sharedMatId, resolvedShared);
        sceneData.assetKeyBySharedMaterialId.emplace(sharedMatId, assetKeyUtf8);
        sceneData.assetDefaultParamsBySharedId.emplace(sharedMatId, assetDefaults);
    }

    sceneData.meshByNodeId.emplace(newId, loaded.mesh);
    sceneData.materialIdByNodeId.emplace(newId, sharedMatId);
    sceneData.sharedMaterialIdByNodeId.emplace(newId, sharedMatId);
    sceneData.isOverrideByNodeId.emplace(newId, false);
    const auto [versionIt, insertedVersion] = sceneData.versions.try_emplace(keyU8, loaded.version);
    (void)versionIt;

    tx->onRollback([&sceneData,
                    insertedVersion,
                    keyU8,
                    newId,
                    createdSharedMat,
                    sharedMatId,
                    prevNextMatId]() noexcept {
        if (insertedVersion) {
            sceneData.versions.erase(keyU8);
        }
        sceneData.isOverrideByNodeId.erase(newId);
        sceneData.sharedMaterialIdByNodeId.erase(newId);
        sceneData.materialIdByNodeId.erase(newId);
        sceneData.meshByNodeId.erase(newId);
        if (createdSharedMat) {
            sceneData.assetDefaultParamsBySharedId.erase(sharedMatId);
            sceneData.assetKeyBySharedMaterialId.erase(sharedMatId);
            sceneData.materialParamsById.erase(sharedMatId);
            sceneData.nextMaterialId = prevNextMatId;
        }
        static_cast<void>(sceneData.scene.removeNode(newId));
    });

    std::optional<SceneSubtreeSnapshot> preparedUndo;
    auto published = tx->publish(
        prepareRender,
        {.rebuildOutline = true, .bumpRevisionWhenUnchanged = true},
        [&]() -> std::expected<void, StaticSceneError> {
            if (!undoSnapshot) {
                return {};
            }
            preparedUndo = session.captureSubtreeSnapshot(newId);
            if (!preparedUndo) {
                return std::unexpected(
                    StaticSceneError{
                        StaticSceneStage::Validate,
                        sceneData.source,
                        "cannot prepare undo snapshot before scene publication"});
            }
            return {};
        });
    if (!published) {
        return std::unexpected(std::move(published.error()));
    }
    if (undoSnapshot) {
        *undoSnapshot = std::move(*preparedUndo);
    }
    return *session.findSceneNode(newId);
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

    return State::publishMesh(
        *this,
        *loaded,
        assetRef,
        std::move(name),
        localTransform,
        parentId,
        prepareRender,
        undoSnapshot);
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

    auto published = State::publishMesh(
        *this,
        *polled.loaded,
        polled.reference,
        std::move(name),
        localTransform,
        parentId,
        prepareRender,
        undoSnapshot);
    if (!published) {
        return std::unexpected(std::move(published.error()));
    }
    return std::optional<SceneNodeDetails>{std::move(*published)};
}

void StaticSceneSession::cancelMeshPrefetch(std::uint64_t prefetchId) {
    if (m_state->loader) {
        m_state->loader->cancelMeshPrefetch(prefetchId);
    }
}

std::expected<SceneNodeDetails, StaticSceneError>
StaticSceneSession::renameNode(std::uint64_t id, std::string name) {
    auto tx = State::EditTransaction::begin(*m_state);
    if (!tx) {
        return std::unexpected(std::move(tx.error()));
    }
    if (auto renamed = tx->active().scene.setName(id, std::move(name)); !renamed) {
        return std::unexpected(detail::sceneError(std::move(renamed.error())));
    }
    tx->commitMetadataOnly(true);
    return *findSceneNode(id);
}

std::expected<SceneNodeDetails, StaticSceneError> StaticSceneSession::duplicateNode(
    std::uint64_t id, const PrepareRender& prepareRender, SceneSubtreeSnapshot* undoSnapshot) {
    auto tx = State::EditTransaction::begin(*m_state);
    if (!tx) {
        return std::unexpected(std::move(tx.error()));
    }
    auto& active = tx->active();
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
        return std::unexpected(detail::sceneError(std::move(addedId.error())));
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

    tx->onRollback([&active, newId, createdOverrideMat, newMatId, prevNextMatId]() noexcept {
        active.isOverrideByNodeId.erase(newId);
        active.sharedMaterialIdByNodeId.erase(newId);
        active.materialIdByNodeId.erase(newId);
        active.meshByNodeId.erase(newId);
        if (createdOverrideMat) {
            active.materialParamsById.erase(newMatId);
            active.nextMaterialId = prevNextMatId;
        }
        static_cast<void>(active.scene.removeNode(newId));
    });

    std::optional<SceneSubtreeSnapshot> preparedUndo;
    auto published = tx->publish(
        prepareRender,
        {.rebuildOutline = true, .bumpRevisionWhenUnchanged = true},
        [&]() -> std::expected<void, StaticSceneError> {
            if (!undoSnapshot) {
                return {};
            }
            preparedUndo = captureSubtreeSnapshot(newId);
            if (!preparedUndo) {
                return std::unexpected(
                    StaticSceneError{
                        StaticSceneStage::Validate,
                        active.source,
                        "cannot prepare undo snapshot before scene publication"});
            }
            return {};
        });
    if (!published) {
        return std::unexpected(std::move(published.error()));
    }
    if (undoSnapshot) {
        *undoSnapshot = std::move(*preparedUndo);
    }
    return *findSceneNode(newId);
}

std::expected<void, StaticSceneError>
StaticSceneSession::removeNode(std::uint64_t id, const PrepareRender& prepareRender) {
    auto tx = State::EditTransaction::begin(*m_state);
    if (!tx) {
        return std::unexpected(std::move(tx.error()));
    }
    auto& active = tx->active();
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

    // StaticScene::removeNode removes only the deleted node's own dirty entries and never marks
    // unrelated nodes dirty; do NOT call acknowledgeChanges(*batch) here so any pending changes on
    // surviving nodes remain intact for retry.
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
    std::unordered_set<std::u8string> liveAssetKeys;
    for (const auto& remainingNode : active.scene.nodes()) {
        if (remainingNode.mesh.has_value()) {
            liveAssetKeys.insert(remainingNode.mesh->asset.generic_u8string());
        }
    }
    std::erase_if(
        active.versions, [&](const auto& entry) { return !liveAssetKeys.contains(entry.first); });
    active.input = std::move(candidate);
    tx->commitAlreadyPublished(true);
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
    auto tx = State::EditTransaction::begin(*m_state);
    if (!tx) {
        return std::unexpected(std::move(tx.error()));
    }
    if (!m_state->loader) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    if (snapshot.nodes.empty() || snapshot.rootId == 0u) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "subtree snapshot is empty"});
    }
    auto& active = tx->active();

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

    auto addedIds = std::make_shared<std::vector<std::uint64_t>>();
    auto createdSharedMatIds = std::make_shared<std::vector<std::uint32_t>>();
    auto createdOverrideMatIds = std::make_shared<std::vector<std::uint32_t>>();
    auto addedVersionKeys = std::make_shared<std::vector<std::u8string>>();
    const std::uint32_t prevNextMatId = active.nextMaterialId;

    tx->onRollback([&active,
                    addedIds,
                    createdSharedMatIds,
                    createdOverrideMatIds,
                    addedVersionKeys,
                    prevNextMatId]() noexcept {
        for (const auto& key : *addedVersionKeys) {
            active.versions.erase(key);
        }
        for (auto it = addedIds->rbegin(); it != addedIds->rend(); ++it) {
            const std::uint64_t nid = *it;
            active.isOverrideByNodeId.erase(nid);
            active.sharedMaterialIdByNodeId.erase(nid);
            active.materialIdByNodeId.erase(nid);
            active.meshByNodeId.erase(nid);
            static_cast<void>(active.scene.removeNode(nid));
        }
        for (const auto mid : *createdOverrideMatIds) {
            active.materialParamsById.erase(mid);
        }
        for (const auto smid : *createdSharedMatIds) {
            active.assetDefaultParamsBySharedId.erase(smid);
            active.assetKeyBySharedMaterialId.erase(smid);
            active.materialParamsById.erase(smid);
        }
        active.nextMaterialId = prevNextMatId;
    });

    for (std::size_t i = 0u; i < snapshot.nodes.size(); ++i) {
        const auto& node = snapshot.nodes[i];
        auto added = active.scene.addNode(node);
        if (!added) {
            return std::unexpected(detail::sceneError(std::move(added.error())));
        }
        const std::uint64_t nid = *added;
        addedIds->push_back(nid);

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
                createdSharedMatIds->push_back(sharedMatId);
                const MaterialParameters assetDefaults =
                    detail::materialParametersFromAsset(loadedMeshes[i]->mesh->material);
                MaterialParameters resolvedShared = assetDefaults;
                if (const auto sharedOv = active.scene.findSharedMaterialOverride(assetKeyUtf8)) {
                    resolvedShared = detail::applySceneMaterialOverrides(resolvedShared, *sharedOv);
                }
                active.materialParamsById.emplace(sharedMatId, resolvedShared);
                active.assetKeyBySharedMaterialId.emplace(sharedMatId, assetKeyUtf8);
                active.assetDefaultParamsBySharedId.emplace(sharedMatId, assetDefaults);
            }

            std::uint32_t assignedMatId = sharedMatId;
            bool isOverride = false;
            if (node.mesh->materialOverride && !node.mesh->materialOverride->empty()) {
                assignedMatId = active.nextMaterialId++;
                createdOverrideMatIds->push_back(assignedMatId);
                const MaterialParameters baseParams = active.materialParamsById.at(sharedMatId);
                active.materialParamsById.emplace(
                    assignedMatId,
                    detail::applySceneMaterialOverrides(baseParams, *node.mesh->materialOverride));
                isOverride = true;
            }

            active.meshByNodeId.emplace(nid, loadedMeshes[i]->mesh);
            active.materialIdByNodeId.emplace(nid, assignedMatId);
            active.sharedMaterialIdByNodeId.emplace(nid, sharedMatId);
            active.isOverrideByNodeId.emplace(nid, isOverride);
            if (active.versions.try_emplace(keyU8, loadedMeshes[i]->version).second) {
                addedVersionKeys->push_back(keyU8);
            }
        }
    }

    auto published =
        tx->publish(prepareRender, {.rebuildOutline = true, .bumpRevisionWhenUnchanged = true});
    if (!published) {
        return std::unexpected(std::move(published.error()));
    }
    return *findSceneNode(snapshot.rootId);
}

} // namespace ar::runtime
