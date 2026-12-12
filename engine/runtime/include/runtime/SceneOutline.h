#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "scene/StaticScene.h"

namespace ar::runtime {

// Owned value snapshot of one scene node for editor hierarchy display; carries no ECS or pointer
// handles.
struct SceneOutlineNode {
    std::uint64_t id = 0u;
    std::uint64_t parentId = 0u;
    std::string name;
    std::string assetName;
    bool hasMesh = false;
    bool visible = true;
    bool castShadows = true;
    bool hasLight = false;
    scene::LocalLightKind lightKind = scene::LocalLightKind::Point;
    bool lightEnabled = true;

    bool operator==(const SceneOutlineNode&) const = default;
};

// Owned scene outline keyed by (sceneGeneration, revision) so UI frames reuse the cached snapshot
// without re-traversing the scene unless the scene was reopened or edited.
struct SceneOutline {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t revision = 0u;
    std::vector<SceneOutlineNode> nodes;

    bool operator==(const SceneOutline&) const = default;
};

// Owned read-only node snapshot for Inspector display and Gizmo placement.
struct SceneNodeDetails {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t id = 0u;
    std::uint64_t parentId = 0u;
    std::string name;
    std::array<float, 3> position{0.F, 0.F, 0.F};
    std::array<float, 4> rotation{0.F, 0.F, 0.F, 1.F};
    std::array<float, 3> scale{1.F, 1.F, 1.F};
    std::array<float, 16> worldMatrix{
        1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 0.F, 0.F, 0.F, 1.F};
    std::array<float, 16> parentWorldMatrix{
        1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 0.F, 0.F, 0.F, 1.F};
    bool hasMesh = false;
    std::string meshAsset;
    bool visible = true;
    bool castShadows = true;
    std::optional<scene::LocalLight> light;

    bool operator==(const SceneNodeDetails&) const = default;
};

struct TransformEditRequest {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    std::array<float, 3> position{0.F, 0.F, 0.F};
    std::array<float, 4> rotation{0.F, 0.F, 0.F, 1.F};
    std::array<float, 3> scale{1.F, 1.F, 1.F};

    bool operator==(const TransformEditRequest&) const = default;
};

struct LightEditRequest {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    std::optional<scene::LocalLight> light;

    bool operator==(const LightEditRequest&) const = default;
};

// Editable PBR material parameter value set; crosses runtime/editor boundary by value.
struct MaterialParameters {
    std::array<float, 4> baseColorFactor{1.F, 1.F, 1.F, 1.F};
    float metallicFactor = 1.F;
    float roughnessFactor = 1.F;
    std::array<float, 3> emissiveFactor{0.F, 0.F, 0.F};
    float normalScale = 1.F;
    float occlusionStrength = 1.F;
    bool doubleSided = false;
    std::array<float, 4> uvScaleOffset{1.F, 1.F, 0.F, 0.F};
    scene::AlphaMode alphaMode = scene::AlphaMode::Opaque;
    float alphaCutoff = 0.5F;

    bool operator==(const MaterialParameters&) const = default;
};

enum class MaterialEditScope { SharedMaterial, InstanceOverride, RestoreShared };

struct MaterialSnapshot {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    std::uint32_t materialId = 0u;
    std::uint32_t affectedInstanceCount = 0u;
    bool isInstanceOverride = false;
    bool hasNormalTexture = false;
    bool hasEmissiveTexture = false;
    bool hasOcclusionTexture = false;
    MaterialParameters parameters{};

    bool operator==(const MaterialSnapshot&) const = default;
};

struct MaterialEditRequest {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    // 0 skips expectedMaterialId verification; non-zero requires matching the node's current ID.
    std::uint32_t expectedMaterialId = 0u;
    MaterialEditScope scope = MaterialEditScope::SharedMaterial;
    MaterialParameters parameters{};
};

// Owned parent-before-child snapshot of a scene subtree for lossless Delete/Create undo & redo.
struct SceneSubtreeSnapshot {
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t rootId = 0u;
    std::vector<scene::SceneNode> nodes;
};

} // namespace ar::runtime
