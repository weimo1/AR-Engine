#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace ar::runtime {

// Owned value snapshot of one scene node for editor hierarchy display; carries no ECS or pointer
// handles.
struct SceneOutlineNode {
    std::uint64_t id = 0u;
    std::uint64_t parentId = 0u;
    std::string name;
    bool hasMesh = false;
    bool visible = true;
    bool castShadows = true;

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

// Owned read-only node snapshot for Inspector display.
struct SceneNodeDetails {
    std::uint64_t id = 0u;
    std::uint64_t parentId = 0u;
    std::string name;
    std::array<float, 3> position{0.F, 0.F, 0.F};
    std::array<float, 4> rotation{0.F, 0.F, 0.F, 1.F};
    std::array<float, 3> scale{1.F, 1.F, 1.F};
    bool hasMesh = false;
    std::string meshAsset;
    bool visible = true;
    bool castShadows = true;

    bool operator==(const SceneNodeDetails&) const = default;
};

} // namespace ar::runtime
