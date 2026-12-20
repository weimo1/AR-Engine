#include "scene/SceneEditTransaction.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "core/Profile.h"

namespace ar::runtime {

StaticSceneSession::State::State(
    std::filesystem::path assetRoot, bool opaqueMaterials, core::JobSystem* jobs) {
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
    auto created = detail::SceneAssetLoader::create(std::move(assetRoot), opaqueMaterials, *jobs);
    if (!created) {
        loaderError = created.error();
    } else {
        loader = std::move(*created);
    }
}

void StaticSceneSession::State::rebuildOutline() {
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

StaticSceneError StaticSceneSession::State::busyError() const {
    return {
        StaticSceneStage::Validate,
        active ? active->source : std::filesystem::path{},
        "Scene edits cannot re-enter PrepareRender"};
}

std::expected<void, StaticSceneError> StaticSceneSession::State::callPrepare(
    const render::StaticRenderInput& input,
    const PrepareRender& callback,
    const render::StaticSceneDelta* delta) {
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

std::expected<StaticSceneSession::State::Extraction, StaticSceneError>
StaticSceneSession::State::extractChanges(std::optional<std::uint32_t> changedMaterial) {
    auto batch = active->scene.prepareChanges();
    if (!batch) {
        return std::unexpected(detail::sceneError(batch.error()));
    }
    Extraction result{std::move(*batch), active->input, 0u};
    std::vector<std::uint64_t> ids;
    ids.reserve(result.changes.entries().size());
    for (const auto& change : result.changes.entries()) {
        // Pure Name metadata edits do not alter GPU draw or local light records.
        if (change.flags == scene::SceneChangeFlags::Name) {
            continue;
        }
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
            changes.begin(), changes.end(), id, [](const scene::SceneChange& a, std::uint64_t b) {
                return a.node.id < b;
            });
        std::optional<scene::SceneNode> materialNode;
        std::array<float, 16> world{};
        const scene::SceneNode* node = nullptr;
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
                return std::unexpected(detail::sceneError(matrix.error()));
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
        const bool lightExists = lightIt != candidate->localLights.end() && lightIt->objectId == id;
        if (node->light.has_value()) {
            auto extractedLight =
                detail::extractWorldLocalLight(id, *node->light, world, active->source);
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
        if (mesh == active->meshByNodeId.end() || material == active->materialIdByNodeId.end()) {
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
            detail::toMaterialOverride(params->second)};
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

std::expected<void, StaticSceneError> StaticSceneSession::State::confirmPublication(
    scene::StaticScene& targetScene,
    const scene::SceneChangeBatch& batch,
    const render::StaticRenderInput& input,
    const render::StaticSceneDelta* delta,
    const PrepareRender& callback,
    const std::filesystem::path& source,
    bool runPrepare) {
    if (publishing) {
        return std::unexpected(busyError());
    }
    if (!targetScene.canAcknowledgeChanges(batch)) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate, source, "foreign or stale scene change batch"});
    }
    if (runPrepare) {
        if (auto prepared = callPrepare(input, callback, delta); !prepared) {
            return std::unexpected(prepared.error());
        }
    }
    // Pre-validated above and re-entrant mutation is blocked while publishing.
    if (auto ack = targetScene.acknowledgeChanges(batch); !ack) {
        return std::unexpected(detail::sceneError(ack.error()));
    }
    return {};
}

std::expected<bool, StaticSceneError>
StaticSceneSession::State::accept(Extraction&& extracted, const PrepareRender& callback) {
    const bool changed = extracted.examined != 0u;
    if (auto confirmed = confirmPublication(
            active->scene,
            extracted.changes,
            *extracted.input,
            &extracted.delta,
            callback,
            active->source,
            changed);
        !confirmed) {
        return std::unexpected(std::move(confirmed.error()));
    }
    active->input = std::move(extracted.input);
    extractionNodeCount = extracted.examined;
    return changed;
}

std::expected<StaticSceneSession::State::EditTransaction, StaticSceneError>
StaticSceneSession::State::EditTransaction::begin(
    State& state,
    std::optional<std::uint64_t> expectedGeneration,
    const char* staleGenerationMessage) {
    if (state.publishing) {
        return std::unexpected(state.busyError());
    }
    if (!state.active) {
        return std::unexpected(
            StaticSceneError{StaticSceneStage::Validate, {}, "there is no active scene"});
    }
    if (expectedGeneration.has_value() && *expectedGeneration != state.sceneGeneration) {
        return std::unexpected(
            StaticSceneError{
                StaticSceneStage::Validate, state.active->source, staleGenerationMessage});
    }
    return EditTransaction(state);
}

StaticSceneSession::State::EditTransaction::EditTransaction(State& state) : m_state(&state) {
    m_rollbacks.reserve(4u);
}

StaticSceneSession::State::EditTransaction::EditTransaction(EditTransaction&& other) noexcept
    : m_state(std::exchange(other.m_state, nullptr)), m_rollbacks(std::move(other.m_rollbacks)),
      m_committed(std::exchange(other.m_committed, true)) {}

StaticSceneSession::State::EditTransaction::~EditTransaction() noexcept {
    if (m_committed || m_state == nullptr || !m_state->active) {
        return;
    }
    for (auto it = m_rollbacks.rbegin(); it != m_rollbacks.rend(); ++it) {
        if (*it) {
            try {
                (*it)();
            } catch (...) {
                // Swallow unexpected allocation/runtime errors during unwinding so destructor
                // rollback never triggers std::terminate.
            }
        }
    }
}

void StaticSceneSession::State::EditTransaction::onRollback(
    std::move_only_function<void()> rollbackFn) {
    m_rollbacks.push_back(std::move(rollbackFn));
}

void StaticSceneSession::State::EditTransaction::reserveRollbacks(std::size_t count) {
    m_rollbacks.reserve(count);
}

std::expected<bool, StaticSceneError> StaticSceneSession::State::EditTransaction::publish(
    const PrepareRender& prepareRender,
    PublishOptions options,
    const std::function<std::expected<void, StaticSceneError>()>& beforeAccept) {
    auto extracted = m_state->extractChanges(options.changedMaterial);
    if (!extracted) {
        return std::unexpected(std::move(extracted.error()));
    }
    if (beforeAccept) {
        if (auto pre = beforeAccept(); !pre) {
            return std::unexpected(std::move(pre.error()));
        }
    }
    auto accepted = m_state->accept(std::move(*extracted), prepareRender);
    if (!accepted) {
        return std::unexpected(std::move(accepted.error()));
    }
    m_committed = true;
    m_rollbacks.clear();
    if (*accepted || options.bumpRevisionWhenUnchanged) {
        advanceRevisions(options.rebuildOutline);
    }
    return *accepted;
}

void StaticSceneSession::State::EditTransaction::commitMetadataOnly(bool rebuildOutline) {
    // Only acknowledge the scene change batch when every pending entry is a pure Name edit.
    // If an earlier failed render edit left unacknowledged transform/light/visibility entries,
    // keep them intact for retry rather than silently clearing them.
    if (auto batch = m_state->active->scene.prepareChanges(); batch) {
        const bool onlyNameChanges =
            std::ranges::all_of(batch->entries(), [](const scene::SceneChange& entry) {
                return entry.flags == scene::SceneChangeFlags::Name;
            });
        if (onlyNameChanges) {
            static_cast<void>(m_state->active->scene.acknowledgeChanges(*batch));
        }
    }
    m_committed = true;
    m_rollbacks.clear();
    advanceRevisions(rebuildOutline);
}

void StaticSceneSession::State::EditTransaction::commitAlreadyPublished(bool rebuildOutline) {
    m_committed = true;
    m_rollbacks.clear();
    advanceRevisions(rebuildOutline);
}

void StaticSceneSession::State::EditTransaction::advanceRevisions(bool rebuildOutline) {
    ++m_state->revision;
    ++m_state->contentRevision;
    if (rebuildOutline) {
        ++m_state->outlineRevision;
        m_state->rebuildOutline();
    }
}

} // namespace ar::runtime
