#include "scene/SceneEditTransaction.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace ar::runtime {
namespace detail {

namespace {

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

} // namespace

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

} // namespace detail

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
    struct MaterialUndoState {
        std::uint64_t objectId = 0u;
        std::uint32_t currentMatId = 0u;
        std::uint32_t targetMatId = 0u;
        std::uint32_t prevNextId = 0u;
        MaterialParameters prevParams{};
        bool prevIsOverride = false;
        bool mutatedMaps = false;
        bool createdNewId = false;
        bool mutatedNodeOverride = false;
        bool mutatedSharedOverride = false;
        std::optional<scene::MaterialParameterOverrides> prevNodeOverride;
        std::optional<std::string> sharedAssetKey;
        std::optional<scene::MaterialParameterOverrides> prevSharedOverride;
    } undo{};

    auto tx = State::EditTransaction::begin(
        *m_state, request.sceneGeneration, "stale sceneGeneration in material edit request");
    if (!tx) {
        return std::unexpected(std::move(tx.error()));
    }
    auto& active = tx->active();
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
        if (const auto err = detail::validateMaterialParameters(request.parameters);
            err.has_value()) {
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

    if (request.scope == MaterialEditScope::RestoreShared && !prevIsOverride &&
        currentMatId == sharedMatId) {
        return *findNodeMaterial(request.objectId);
    }

    undo.objectId = request.objectId;
    undo.currentMatId = currentMatId;
    undo.targetMatId = currentMatId;
    undo.prevNextId = prevNextId;
    undo.prevParams = prevParams;
    undo.prevIsOverride = prevIsOverride;
    undo.prevNodeOverride = prevNodeOverride;
    undo.sharedAssetKey = sharedAssetKey;
    undo.prevSharedOverride = prevSharedOverride;

    // Register rollback BEFORE mutating any map or authoritative scene field so an allocation
    // failure mid-edit cannot leave state split. Restoring existing map keys uses in-place lookup
    // (no allocations), and erasing an orphaned override material is deferred until after publish()
    // succeeds so rollback never has to re-allocate a map node.
    tx->onRollback([&active, &undo]() {
        if (undo.mutatedMaps) {
            if (undo.createdNewId) {
                active.materialParamsById.erase(undo.targetMatId);
                active.nextMaterialId = undo.prevNextId;
            } else if (const auto it = active.materialParamsById.find(undo.currentMatId);
                       it != active.materialParamsById.end()) {
                it->second = undo.prevParams;
            }
            if (const auto idIt = active.materialIdByNodeId.find(undo.objectId);
                idIt != active.materialIdByNodeId.end()) {
                idIt->second = undo.currentMatId;
            }
            if (const auto ovIt = active.isOverrideByNodeId.find(undo.objectId);
                ovIt != active.isOverrideByNodeId.end()) {
                ovIt->second = undo.prevIsOverride;
            }
        }
        if (undo.mutatedNodeOverride) {
            static_cast<void>(
                active.scene.setNodeMaterialOverride(undo.objectId, undo.prevNodeOverride));
        }
        if (undo.mutatedSharedOverride && undo.sharedAssetKey) {
            static_cast<void>(active.scene.setSharedMaterialOverride(
                *undo.sharedAssetKey, undo.prevSharedOverride));
        }
    });

    std::uint32_t targetMatId = currentMatId;
    std::optional<std::uint32_t> orphanOverrideToEraseAfterCommit;

    if (request.scope == MaterialEditScope::RestoreShared) {
        targetMatId = sharedMatId;
        undo.targetMatId = targetMatId;
        undo.mutatedMaps = true;
        active.materialIdByNodeId.at(request.objectId) = sharedMatId;
        active.isOverrideByNodeId.at(request.objectId) = false;
        std::uint32_t remainingRefs = 0u;
        for (const auto& [nodeId, assignedId] : active.materialIdByNodeId) {
            (void)nodeId;
            if (assignedId == currentMatId) {
                ++remainingRefs;
            }
        }
        if (currentMatId != sharedMatId && remainingRefs == 0u) {
            orphanOverrideToEraseAfterCommit = currentMatId;
        }
        undo.mutatedNodeOverride = true;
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
            undo.mutatedMaps = true;
            active.materialParamsById.at(currentMatId) = request.parameters;
        } else {
            targetMatId = active.nextMaterialId++;
            undo.targetMatId = targetMatId;
            undo.createdNewId = true;
            undo.mutatedMaps = true;
            active.materialParamsById.emplace(targetMatId, request.parameters);
            active.materialIdByNodeId.at(request.objectId) = targetMatId;
            active.isOverrideByNodeId.at(request.objectId) = true;
        }
        undo.mutatedNodeOverride = true;
        static_cast<void>(active.scene.setNodeMaterialOverride(
            request.objectId, detail::toFullSceneMaterialOverrides(request.parameters)));
    } else {
        undo.mutatedMaps = true;
        active.materialParamsById.at(currentMatId) = request.parameters;
        if (prevIsOverride) {
            undo.mutatedNodeOverride = true;
            static_cast<void>(active.scene.setNodeMaterialOverride(
                request.objectId, detail::toFullSceneMaterialOverrides(request.parameters)));
        } else if (sharedAssetKey) {
            const auto defIt = active.assetDefaultParamsBySharedId.find(sharedMatId);
            const std::optional<scene::MaterialParameterOverrides> diff =
                defIt != active.assetDefaultParamsBySharedId.end()
                    ? detail::diffSceneMaterialOverrides(defIt->second, request.parameters)
                    : std::optional<scene::MaterialParameterOverrides>(
                          detail::toFullSceneMaterialOverrides(request.parameters));
            undo.mutatedSharedOverride = true;
            static_cast<void>(active.scene.setSharedMaterialOverride(*sharedAssetKey, diff));
        }
    }

    auto published = tx->publish(
        prepareRender,
        {.changedMaterial = targetMatId,
         .rebuildOutline = false,
         .bumpRevisionWhenUnchanged = true});
    if (!published) {
        return std::unexpected(std::move(published.error()));
    }
    if (orphanOverrideToEraseAfterCommit.has_value()) {
        active.materialParamsById.erase(*orphanOverrideToEraseAfterCommit);
    }
    return *findNodeMaterial(request.objectId);
}

} // namespace ar::runtime
