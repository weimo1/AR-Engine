#include "scene/StaticScene.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <numbers>
#include <limits>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#ifndef GLM_FORCE_RADIANS
#define GLM_FORCE_RADIANS
#endif
#ifndef GLM_FORCE_DEPTH_ZERO_TO_ONE
#define GLM_FORCE_DEPTH_ZERO_TO_ONE
#endif
#include <glm/ext/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/mat3x3.hpp>
#include <glm/mat4x4.hpp>

#include <entt/entity/registry.hpp>
#include <nlohmann/json.hpp>

namespace ar::scene {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr std::size_t maxSceneBytes = 32 * 1024 * 1024;
constexpr std::size_t maxInstances = 65536;

std::unexpected<FileError> fail(FileStage stage, const fs::path& source, std::string message) {
    return std::unexpected(FileError{stage, source, std::move(message)});
}

float number(const Json& value) {
    if (!value.is_number()) {
        throw std::invalid_argument("expected numeric value");
    }
    const auto result = value.get<float>();
    if (!std::isfinite(result)) {
        throw std::invalid_argument("number must be finite");
    }
    return result;
}

template <std::size_t N> std::array<float, N> vector(const Json& value) {
    if (!value.is_array() || value.size() != N) {
        throw std::invalid_argument("invalid vector length");
    }
    std::array<float, N> result{};
    std::ranges::transform(value, result.begin(), number);
    return result;
}

void validateUnitQuaternion(const std::array<float, 4>& q) {
    double lengthSquared = 0.0;
    for (const float component : q) {
        if (!std::isfinite(component)) {
            throw std::invalid_argument("quaternion components must be finite");
        }
        lengthSquared += static_cast<double>(component) * component;
    }
    if (std::abs(lengthSquared - 1.0) > 0.001) {
        throw std::invalid_argument("quaternion must have unit length");
    }
}

void validateTransform(const Transform& transform) {
    for (const float c : transform.position) {
        if (!std::isfinite(c)) {
            throw std::invalid_argument("transform position must be finite");
        }
    }
    validateUnitQuaternion(transform.rotation);
    for (const float c : transform.scale) {
        if (!std::isfinite(c)) {
            throw std::invalid_argument("transform scale must be finite");
        }
    }
}

std::array<float, 4> quaternion(const Json& value) {
    const auto result = vector<4>(value);
    validateUnitQuaternion(result);
    return result;
}

glm::mat4 composeLocalMatrix(const Transform& transform) {
    const auto& [px, py, pz] = transform.position;
    const auto& [x, y, z, w] = transform.rotation;
    const auto& [sx, sy, sz] = transform.scale;
    const glm::quat rot = glm::normalize(glm::quat(w, x, y, z));
    return glm::translate(glm::mat4(1.F), glm::vec3{px, py, pz}) * glm::mat4_cast(rot) *
           glm::scale(glm::mat4(1.F), glm::vec3{sx, sy, sz});
}

std::array<float, 16> toArray(const glm::mat4& matrix) {
    std::array<float, 16> result{};
    std::copy_n(glm::value_ptr(matrix), result.size(), result.begin());
    return result;
}

std::expected<Transform, std::string> decomposeTrs(const glm::mat4& matrix) {
    const auto raw = toArray(matrix);
    if (!std::ranges::all_of(raw, [](float v) { return std::isfinite(v); })) {
        return std::unexpected("reparented local matrix is non-finite");
    }
    const glm::vec3 pos(matrix[3]);
    const glm::vec3 c0(matrix[0]);
    const glm::vec3 c1(matrix[1]);
    const glm::vec3 c2(matrix[2]);
    float sx = glm::length(c0);
    const float sy = glm::length(c1);
    const float sz = glm::length(c2);
    if (sx <= 1e-7F || sy <= 1e-7F || sz <= 1e-7F) {
        return std::unexpected("degenerate scale cannot be decomposed during KeepWorld reparent");
    }
    if (glm::determinant(glm::mat3(c0, c1, c2)) < 0.F) {
        sx = -sx;
    }
    const glm::mat3 rotMat(c0 / sx, c1 / sy, c2 / sz);
    const glm::quat q = glm::normalize(glm::quat_cast(rotMat));
    Transform result{
        {pos.x, pos.y, pos.z},
        {q.x, q.y, q.z, q.w},
        {sx, sy, sz},
    };
    try {
        validateTransform(result);
    } catch (const std::invalid_argument& ex) {
        return std::unexpected(ex.what());
    }
    return result;
}

Camera readCamera(const Json& value) {
    Camera camera{
        vector<3>(value.at("position")),
        quaternion(value.at("orientation")),
        number(value.at("fov_y")),
        number(value.at("near")),
        number(value.at("far"))};
    if (camera.verticalFovRadians <= 0 || camera.verticalFovRadians >= std::numbers::pi_v<float> ||
        camera.nearPlane <= 0 || camera.nearPlane >= camera.farPlane) {
        throw std::invalid_argument("invalid camera field of view or clip planes");
    }
    return camera;
}

DirectionalLight readDirectionalLight(const Json& value) {
    if (!value.is_object()) {
        throw std::invalid_argument("directional_light must be a JSON object");
    }
    DirectionalLight light{};
    light.direction = vector<3>(value.at("direction"));
    const double lengthSquared = static_cast<double>(light.direction[0]) * light.direction[0] +
                                 static_cast<double>(light.direction[1]) * light.direction[1] +
                                 static_cast<double>(light.direction[2]) * light.direction[2];
    if (!std::isfinite(lengthSquared) || lengthSquared <= 1e-12) {
        throw std::invalid_argument("directional_light direction must be finite and non-zero");
    }
    if (const auto it = value.find("color"); it != value.end()) {
        light.color = vector<3>(*it);
        for (const float channel : light.color) {
            if (channel < 0.F) {
                throw std::invalid_argument(
                    "directional_light color components must be non-negative");
            }
        }
    }
    if (const auto it = value.find("intensity"); it != value.end()) {
        light.intensity = number(*it);
        if (light.intensity < 0.F) {
            throw std::invalid_argument("directional_light intensity must be non-negative");
        }
    }
    if (const auto it = value.find("cast_shadows"); it != value.end()) {
        if (!it->is_boolean()) {
            throw std::invalid_argument("directional_light cast_shadows must be a boolean");
        }
        light.castShadows = it->get<bool>();
    }
    return light;
}

fs::path readAssetPath(const Json& value) {
    const auto key = value.get<std::string>();
    if (key.empty() || key.find_first_of(":\\") != std::string::npos ||
        key.find('\0') != std::string::npos) {
        throw std::invalid_argument("asset must be a relative path using forward slashes");
    }
    const fs::path reference(std::u8string(key.begin(), key.end()));
    auto asset = reference.lexically_normal();
    if (asset.has_root_path() || asset.empty() || *asset.begin() == ".." ||
        asset.extension() != ".gltf") {
        throw std::invalid_argument("invalid relative glTF asset path");
    }
    return asset;
}

std::optional<std::string> validateMaterialOverrides(const MaterialParameterOverrides& ov) {
    const auto finite = [](float v) { return std::isfinite(v); };
    if (ov.baseColorFactor) {
        if (!std::ranges::all_of(*ov.baseColorFactor, finite)) {
            return "material base_color contains non-finite values";
        }
        for (float c : *ov.baseColorFactor) {
            if (c < 0.F || c > 1.F) {
                return "material base_color channels must lie in [0, 1]";
            }
        }
    }
    if (ov.metallicFactor &&
        (!finite(*ov.metallicFactor) || *ov.metallicFactor < 0.F || *ov.metallicFactor > 1.F)) {
        return "material metallic must lie in [0, 1]";
    }
    if (ov.roughnessFactor &&
        (!finite(*ov.roughnessFactor) || *ov.roughnessFactor < 0.F || *ov.roughnessFactor > 1.F)) {
        return "material roughness must lie in [0, 1]";
    }
    if (ov.emissiveFactor) {
        if (!std::ranges::all_of(*ov.emissiveFactor, finite)) {
            return "material emissive contains non-finite values";
        }
        for (float e : *ov.emissiveFactor) {
            if (e < 0.F || e > 65504.F) {
                return "material emissive channels must lie in [0, 65504]";
            }
        }
    }
    if (ov.normalScale &&
        (!finite(*ov.normalScale) || *ov.normalScale < 0.F || *ov.normalScale > 4.F)) {
        return "material normal_scale must lie in [0, 4]";
    }
    if (ov.occlusionStrength && (!finite(*ov.occlusionStrength) || *ov.occlusionStrength < 0.F ||
                                 *ov.occlusionStrength > 1.F)) {
        return "material occlusion_strength must lie in [0, 1]";
    }
    if (ov.uvScaleOffset) {
        if (!std::ranges::all_of(*ov.uvScaleOffset, finite)) {
            return "material uv_scale_offset contains non-finite values";
        }
        if (std::abs((*ov.uvScaleOffset)[0]) <= 1e-6F ||
            std::abs((*ov.uvScaleOffset)[1]) <= 1e-6F) {
            return "material uv_scale_offset scale components must be non-zero";
        }
    }
    if (ov.alphaMode && (*ov.alphaMode != AlphaMode::Opaque && *ov.alphaMode != AlphaMode::Mask &&
                         *ov.alphaMode != AlphaMode::Blend)) {
        return "material alpha_mode must be opaque, mask, or blend";
    }
    if (ov.alphaCutoff && (!finite(*ov.alphaCutoff) || *ov.alphaCutoff < 0.F)) {
        return "material alpha_cutoff must be finite and non-negative";
    }
    return std::nullopt;
}

MaterialParameterOverrides readMaterialOverrides(const Json& value) {
    if (!value.is_object()) {
        throw std::invalid_argument("material override entry must be a JSON object");
    }
    MaterialParameterOverrides ov{};
    if (const auto it = value.find("base_color"); it != value.end() && !it->is_null()) {
        ov.baseColorFactor = vector<4>(*it);
    }
    if (const auto it = value.find("metallic"); it != value.end() && !it->is_null()) {
        ov.metallicFactor = number(*it);
    }
    if (const auto it = value.find("roughness"); it != value.end() && !it->is_null()) {
        ov.roughnessFactor = number(*it);
    }
    if (const auto it = value.find("emissive"); it != value.end() && !it->is_null()) {
        ov.emissiveFactor = vector<3>(*it);
    }
    if (const auto it = value.find("normal_scale"); it != value.end() && !it->is_null()) {
        ov.normalScale = number(*it);
    }
    if (const auto it = value.find("occlusion_strength"); it != value.end() && !it->is_null()) {
        ov.occlusionStrength = number(*it);
    }
    if (const auto it = value.find("double_sided"); it != value.end() && !it->is_null()) {
        if (!it->is_boolean()) {
            throw std::invalid_argument("material double_sided must be a boolean");
        }
        ov.doubleSided = it->get<bool>();
    }
    if (const auto it = value.find("uv_scale_offset"); it != value.end() && !it->is_null()) {
        ov.uvScaleOffset = vector<4>(*it);
    }
    if (const auto it = value.find("alpha_mode"); it != value.end() && !it->is_null()) {
        if (!it->is_string()) {
            throw std::invalid_argument("material alpha_mode must be a string");
        }
        const auto modeStr = it->get<std::string>();
        if (modeStr == "opaque") {
            ov.alphaMode = AlphaMode::Opaque;
        } else if (modeStr == "mask") {
            ov.alphaMode = AlphaMode::Mask;
        } else if (modeStr == "blend") {
            ov.alphaMode = AlphaMode::Blend;
        } else {
            throw std::invalid_argument(
                "material alpha_mode must be \"opaque\", \"mask\", or \"blend\"");
        }
    }
    if (const auto it = value.find("alpha_cutoff"); it != value.end() && !it->is_null()) {
        ov.alphaCutoff = number(*it);
    }
    if (const auto err = validateMaterialOverrides(ov); err.has_value()) {
        throw std::invalid_argument(*err);
    }
    return ov;
}

Json writeMaterialOverrides(const MaterialParameterOverrides& ov) {
    Json out = Json::object();
    if (ov.baseColorFactor) {
        out["base_color"] = *ov.baseColorFactor;
    }
    if (ov.metallicFactor) {
        out["metallic"] = *ov.metallicFactor;
    }
    if (ov.roughnessFactor) {
        out["roughness"] = *ov.roughnessFactor;
    }
    if (ov.emissiveFactor) {
        out["emissive"] = *ov.emissiveFactor;
    }
    if (ov.normalScale) {
        out["normal_scale"] = *ov.normalScale;
    }
    if (ov.occlusionStrength) {
        out["occlusion_strength"] = *ov.occlusionStrength;
    }
    if (ov.doubleSided) {
        out["double_sided"] = *ov.doubleSided;
    }
    if (ov.uvScaleOffset) {
        out["uv_scale_offset"] = *ov.uvScaleOffset;
    }
    if (ov.alphaMode) {
        switch (*ov.alphaMode) {
        case AlphaMode::Opaque:
            out["alpha_mode"] = "opaque";
            break;
        case AlphaMode::Mask:
            out["alpha_mode"] = "mask";
            break;
        case AlphaMode::Blend:
            out["alpha_mode"] = "blend";
            break;
        }
    }
    if (ov.alphaCutoff) {
        out["alpha_cutoff"] = *ov.alphaCutoff;
    }
    return out;
}

std::optional<std::string> validateLocalLight(const LocalLight& light) {
    if (light.kind != LocalLightKind::Point && light.kind != LocalLightKind::Spot) {
        return "local light kind must be Point or Spot";
    }
    for (const float c : light.color) {
        if (!std::isfinite(c) || c < 0.F) {
            return "local light color channels must be finite and non-negative";
        }
    }
    if (!std::isfinite(light.intensity) || light.intensity < 0.F) {
        return "local light intensity must be finite and non-negative (candela)";
    }
    if (!std::isfinite(light.range) || light.range <= 0.F) {
        return "local light range must be finite and strictly positive";
    }
    if (!std::isfinite(light.innerConeRadians) || !std::isfinite(light.outerConeRadians)) {
        return "local light cone angles must be finite";
    }
    if (light.kind == LocalLightKind::Spot) {
        constexpr float kHalfPi = std::numbers::pi_v<float> * 0.5F;
        if (light.innerConeRadians < 0.F || light.innerConeRadians >= light.outerConeRadians ||
            light.outerConeRadians > kHalfPi) {
            return "spot light cone angles require 0 <= innerConeRadians < outerConeRadians <= "
                   "pi/2";
        }
    }
    return std::nullopt;
}

LocalLight readLocalLight(const Json& value) {
    if (!value.is_object()) {
        throw std::invalid_argument("node light must be a JSON object");
    }
    LocalLight light{};
    const auto& type = value.at("type");
    if (!type.is_string()) {
        throw std::invalid_argument("node light type must be a string");
    }
    const auto typeStr = type.get<std::string>();
    if (typeStr == "point") {
        light.kind = LocalLightKind::Point;
    } else if (typeStr == "spot") {
        light.kind = LocalLightKind::Spot;
    } else {
        throw std::invalid_argument("node light type must be \"point\" or \"spot\"");
    }
    if (const auto it = value.find("color"); it != value.end() && !it->is_null()) {
        light.color = vector<3>(*it);
    }
    if (const auto it = value.find("intensity"); it != value.end() && !it->is_null()) {
        light.intensity = number(*it);
    }
    if (const auto it = value.find("range"); it != value.end() && !it->is_null()) {
        light.range = number(*it);
    }
    if (const auto it = value.find("inner_cone"); it != value.end() && !it->is_null()) {
        light.innerConeRadians = number(*it);
    }
    if (const auto it = value.find("outer_cone"); it != value.end() && !it->is_null()) {
        light.outerConeRadians = number(*it);
    }
    if (const auto it = value.find("enabled"); it != value.end() && !it->is_null()) {
        if (!it->is_boolean()) {
            throw std::invalid_argument("node light enabled must be a boolean");
        }
        light.enabled = it->get<bool>();
    }
    if (const auto err = validateLocalLight(light); err.has_value()) {
        throw std::invalid_argument(*err);
    }
    return light;
}

Json writeLocalLight(const LocalLight& light) {
    Json out = Json::object();
    out["type"] = (light.kind == LocalLightKind::Spot) ? "spot" : "point";
    out["color"] = light.color;
    out["intensity"] = light.intensity;
    out["range"] = light.range;
    if (light.kind == LocalLightKind::Spot) {
        out["inner_cone"] = light.innerConeRadians;
        out["outer_cone"] = light.outerConeRadians;
    }
    out["enabled"] = light.enabled;
    return out;
}

SceneNode readSceneNode(const Json& value, int schemaVersion) {
    const auto& id = value.at("id");
    if (!id.is_number_unsigned() || id.get<std::uint64_t>() == 0u) {
        throw std::invalid_argument("object ID must be a positive integer");
    }
    SceneNode node;
    node.id = id.get<std::uint64_t>();
    node.localTransform = Transform{
        vector<3>(value.at("position")),
        quaternion(value.at("rotation")),
        vector<3>(value.at("scale"))};

    if (schemaVersion == 1) {
        node.parentId = kNoParent;
        node.mesh = MeshRenderer{readAssetPath(value.at("asset")), true, true};
        return node;
    }

    if (const auto it = value.find("name"); it != value.end() && !it->is_null()) {
        if (!it->is_string()) {
            throw std::invalid_argument("node name must be a string");
        }
        node.name = it->get<std::string>();
        if (node.name.find('\0') != std::string::npos) {
            throw std::invalid_argument("node name must not contain NUL bytes");
        }
    }
    if (const auto it = value.find("parent"); it != value.end() && !it->is_null()) {
        if (!it->is_number_unsigned()) {
            throw std::invalid_argument("parent ID must be an unsigned integer or null");
        }
        node.parentId = it->get<std::uint64_t>();
    }
    if (const auto it = value.find("asset"); it != value.end() && !it->is_null()) {
        MeshRenderer renderer{readAssetPath(*it), true, true};
        if (const auto vis = value.find("visible"); vis != value.end()) {
            if (!vis->is_boolean()) {
                throw std::invalid_argument("visible must be a boolean");
            }
            renderer.visible = vis->get<bool>();
        }
        if (const auto cast = value.find("cast_shadows"); cast != value.end()) {
            if (!cast->is_boolean()) {
                throw std::invalid_argument("cast_shadows must be a boolean");
            }
            renderer.castShadows = cast->get<bool>();
        }
        if (const auto matOv = value.find("material_override");
            matOv != value.end() && !matOv->is_null()) {
            auto parsedOv = readMaterialOverrides(*matOv);
            if (!parsedOv.empty()) {
                renderer.materialOverride = std::move(parsedOv);
            }
        }
        node.mesh = std::move(renderer);
    }
    if (const auto it = value.find("light"); it != value.end() && !it->is_null()) {
        node.light = readLocalLight(*it);
    }
    return node;
}

std::expected<void, FileError> saveFile(const fs::path& destination, const std::string& bytes) {
    static std::atomic<std::uint64_t> sequence{0};
    auto temp = destination;
    temp += ".ar-scene-" +
            std::to_string(std::chrono::system_clock::now().time_since_epoch().count()) + "-" +
            std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + ".tmp";
    std::FILE* file = nullptr;
#ifdef _WIN32
    if (_wfopen_s(&file, temp.c_str(), L"wbx") != 0) {
        file = nullptr;
    }
#else
    file = std::fopen(temp.c_str(), "wbx");
#endif
    if (!file) {
        return fail(FileStage::Save, destination, "could not create a temporary scene file");
    }
    const bool written = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
    const bool closed = std::fclose(file) == 0;
    std::error_code error;
    if (written && closed) {
        fs::rename(temp, destination, error);
        if (!error) {
            return {};
        }
    }
    std::error_code ignored;
    fs::remove(temp, ignored);
    return fail(FileStage::Save, destination, "could not write or replace the scene file");
}

struct NodeIdComp {
    std::uint64_t id = 0u;
};

struct NodeNameComp {
    std::string name;
};

struct NodeHierarchyComp {
    std::uint64_t parentId = kNoParent;
};

struct NodeChangeComp {
    SceneChangeFlags flags = SceneChangeFlags::None;
    std::uint64_t revision = 0;
};

struct NodeTransformComp {
    Transform local;
    glm::mat4 world{1.F};
    bool dirty = true;
};

} // namespace

struct StaticScene::Data {
    int sourceVersion = 1;
    fs::path sourcePath;
    entt::registry registry;
    std::unordered_map<std::uint64_t, entt::entity> byId;
    std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> children;
    struct TraversalEntry {
        std::uint64_t id = 0u;
        std::size_t depth = 0u;
    };

    std::vector<std::uint64_t> dirtyIds;
    mutable std::vector<TraversalEntry> traversal;
    mutable bool traversalInUse = false;
    std::shared_ptr<const void> identity = std::make_shared<const std::uint8_t>(0);
    std::uint64_t revision = 1, acknowledged = 0;
    Camera camera;
    std::optional<DirectionalLight> directionalLight;
    std::map<std::string, MaterialParameterOverrides> sharedMaterialOverrides;

    entt::entity findEntity(std::uint64_t id) const noexcept {
        const auto it = byId.find(id);
        return it == byId.end() ? entt::null : it->second;
    }

    void markChanged(std::uint64_t id, SceneChangeFlags flags) {
        auto& change = registry.get<NodeChangeComp>(findEntity(id));
        if (change.flags == SceneChangeFlags::None) {
            dirtyIds.push_back(id); // Capacity reserved for every loaded node.
        }
        change.flags = change.flags | flags;
        change.revision = revision;
    }

    void ensureTraversalCapacity() const {
        if (traversal.capacity() < byId.size()) {
            traversal.reserve(byId.size());
        }
    }

    // Preorder traversal (root included, parent before children) reusing pre-reserved scratch.
    // Visitors must not mutate hierarchy structure or re-enter visitSubtreePreorder.
    template <typename Visitor>
    void visitSubtreePreorder(std::uint64_t rootId, Visitor&& visitor) const {
        assert(!traversalInUse && "visitSubtreePreorder does not allow re-entrant traversal");
        struct ScratchGuard {
            bool& flag;
            std::vector<TraversalEntry>& buf;
            ~ScratchGuard() noexcept {
                buf.clear();
                flag = false;
            }
        } guard{traversalInUse, traversal};
        traversalInUse = true;

        const auto& childrenByParent = children;
        traversal.clear();
        traversal.push_back(TraversalEntry{rootId, 0u});
        while (!traversal.empty()) {
            const auto [current, depth] = traversal.back();
            traversal.pop_back();
            visitor(current, depth);
            if (const auto it = childrenByParent.find(current); it != childrenByParent.end()) {
                for (const std::uint64_t childId : it->second) {
                    traversal.push_back(TraversalEntry{childId, depth + 1u});
                }
            }
        }
    }

    void markSubtreeDirty(std::uint64_t rootId) {
        visitSubtreePreorder(rootId, [&](std::uint64_t current, std::size_t) {
            const entt::entity entity = findEntity(current);
            if (entity == entt::null) {
                return;
            }
            registry.get<NodeTransformComp>(entity).dirty = true;
            markChanged(current, SceneChangeFlags::WorldTransform);
        });
    }

    std::size_t subtreeHeight(std::uint64_t rootId) const {
        std::size_t maxHeight = 0u;
        visitSubtreePreorder(rootId, [&](std::uint64_t, std::size_t depth) {
            maxHeight = (std::max)(maxHeight, depth);
        });
        return maxHeight;
    }

    // Shared hierarchy placement rule used by both setParent() and addNode():
    // rejects missing parents, self/ancestor cycles, and depths exceeding kMaxHierarchyDepth.
    [[nodiscard]] std::expected<void, FileError> validateHierarchyPlacement(
        std::uint64_t nodeId, std::uint64_t parentId, std::size_t movingSubtreeHeight) const {
        if (parentId == kNoParent) {
            return {};
        }
        if (nodeId != kNoParent && parentId == nodeId) {
            return fail(
                FileStage::Validate,
                sourcePath,
                "object " + std::to_string(nodeId) + " cannot be parented to itself");
        }
        if (findEntity(parentId) == entt::null) {
            return fail(
                FileStage::Validate, sourcePath, "unknown parent ID " + std::to_string(parentId));
        }
        std::size_t parentDepth = 0u;
        std::uint64_t cursor = parentId;
        while (cursor != kNoParent) {
            if (nodeId != kNoParent && cursor == nodeId) {
                return fail(
                    FileStage::Validate,
                    sourcePath,
                    "reparenting object " + std::to_string(nodeId) + " under descendant " +
                        std::to_string(parentId) + " would form a cycle");
            }
            const entt::entity parentEnt = findEntity(cursor);
            cursor = (parentEnt != entt::null)
                         ? registry.get<const NodeHierarchyComp>(parentEnt).parentId
                         : kNoParent;
            if (cursor != kNoParent) {
                ++parentDepth;
            }
        }
        const std::size_t maxResultDepth = parentDepth + 1u + movingSubtreeHeight;
        if (maxResultDepth > kMaxHierarchyDepth) {
            return fail(
                FileStage::Validate,
                sourcePath,
                "placing object " + std::to_string(nodeId) +
                    " exceeds maximum hierarchy depth of " + std::to_string(kMaxHierarchyDepth));
        }
        return {};
    }

    glm::mat4 evaluateWorldMatrix(std::uint64_t id) const {
        auto& mutableRegistry = const_cast<entt::registry&>(registry);
        std::vector<entt::entity> chain;
        std::uint64_t cursor = id;
        glm::mat4 parentWorld(1.F);
        while (cursor != kNoParent) {
            const entt::entity entity = findEntity(cursor);
            const auto& transform = mutableRegistry.get<const NodeTransformComp>(entity);
            if (!transform.dirty) {
                parentWorld = transform.world;
                break;
            }
            chain.push_back(entity);
            cursor = registry.get<const NodeHierarchyComp>(entity).parentId;
        }
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            auto& transform = mutableRegistry.get<NodeTransformComp>(*it);
            parentWorld = parentWorld * composeLocalMatrix(transform.local);
            transform.world = parentWorld;
            transform.dirty = false;
        }
        return mutableRegistry.get<const NodeTransformComp>(findEntity(id)).world;
    }

    SceneNode readNode(entt::entity entity) const {
        SceneNode node;
        node.id = registry.get<const NodeIdComp>(entity).id;
        node.parentId = registry.get<const NodeHierarchyComp>(entity).parentId;
        node.name = registry.get<const NodeNameComp>(entity).name;
        node.localTransform = registry.get<const NodeTransformComp>(entity).local;
        if (const auto* mesh = registry.try_get<const MeshRenderer>(entity); mesh != nullptr) {
            node.mesh = *mesh;
        }
        if (const auto* light = registry.try_get<const LocalLight>(entity); light != nullptr) {
            node.light = *light;
        }
        return node;
    }
};

StaticScene::StaticScene(std::unique_ptr<Data> data) : m_data(std::move(data)) {}
StaticScene::~StaticScene() = default;
StaticScene::StaticScene(StaticScene&&) noexcept = default;
StaticScene& StaticScene::operator=(StaticScene&&) noexcept = default;

std::expected<StaticScene, FileError> StaticScene::load(const fs::path& source) {
    std::error_code error;
    if (!fs::is_regular_file(source, error)) {
        return fail(FileStage::Read, source, "scene is missing or not a regular file");
    }
    std::ifstream stream(source, std::ios::binary | std::ios::ate);
    const auto size = stream.tellg();
    if (size < 0 || static_cast<std::uintmax_t>(size) > maxSceneBytes) {
        return fail(
            FileStage::Read, source, "could not read scene size or scene exceeds byte limit");
    }
    std::string bytes(static_cast<std::size_t>(size), '\0');
    stream.seekg(0);
    if (!stream.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
        return fail(FileStage::Read, source, "could not read scene bytes");
    }
    auto document = Json::parse(bytes, nullptr, false);
    if (document.is_discarded()) {
        return fail(FileStage::Parse, source, "invalid scene JSON");
    }
    try {
        const auto& version = document.at("version");
        if (!version.is_number_integer()) {
            return fail(FileStage::Validate, source, "unsupported scene version");
        }
        const int schemaVersion = version.get<int>();
        if (schemaVersion != 1 && schemaVersion != 2) {
            return fail(FileStage::Validate, source, "unsupported scene version");
        }
        const auto& objects = document.at("objects");
        if (!objects.is_array() || objects.size() > maxInstances) {
            return fail(FileStage::Validate, source, "invalid object array or too many instances");
        }
        auto data = std::make_unique<Data>();
        data->sourceVersion = schemaVersion;
        data->sourcePath = source;
        data->camera = readCamera(document.at("camera"));
        if (const auto light = document.find("directional_light"); light != document.end()) {
            data->directionalLight = readDirectionalLight(*light);
        }
        if (schemaVersion >= 2) {
            if (const auto sharedMats = document.find("shared_materials");
                sharedMats != document.end() && !sharedMats->is_null()) {
                if (!sharedMats->is_object()) {
                    return fail(
                        FileStage::Validate, source, "shared_materials must be a JSON object");
                }
                for (const auto& [assetKey, entry] : sharedMats->items()) {
                    if (assetKey.empty() || assetKey.find('\0') != std::string::npos) {
                        return fail(
                            FileStage::Validate,
                            source,
                            "shared_materials key must be a non-empty UTF-8 string");
                    }
                    auto parsedOv = readMaterialOverrides(entry);
                    if (!parsedOv.empty()) {
                        data->sharedMaterialOverrides.emplace(assetKey, std::move(parsedOv));
                    }
                }
            }
        }

        std::vector<SceneNode> parsedNodes;
        parsedNodes.reserve(objects.size());
        std::size_t localLightCount = 0u;
        for (const auto& object : objects) {
            auto node = readSceneNode(object, schemaVersion);
            if (data->byId.contains(node.id)) {
                return fail(
                    FileStage::Validate, source, "duplicate object ID " + std::to_string(node.id));
            }
            if (node.light.has_value()) {
                if (++localLightCount > kMaxLocalLights) {
                    return fail(
                        FileStage::Validate,
                        source,
                        "scene exceeds maximum local light count of " +
                            std::to_string(kMaxLocalLights));
                }
            }
            const auto entity = data->registry.create();
            data->registry.emplace<NodeIdComp>(entity, node.id);
            data->registry.emplace<NodeNameComp>(entity, node.name);
            data->registry.emplace<NodeHierarchyComp>(entity, node.parentId);
            data->registry.emplace<NodeTransformComp>(
                entity, NodeTransformComp{node.localTransform, glm::mat4(1.F), true});
            if (node.mesh.has_value()) {
                data->registry.emplace<MeshRenderer>(entity, *node.mesh);
            }
            if (node.light.has_value()) {
                data->registry.emplace<LocalLight>(entity, *node.light);
            }
            data->byId.emplace(node.id, entity);
            parsedNodes.push_back(std::move(node));
        }

        // Validate every parent reference exists and detect hierarchy cycles via 3-color DFS.
        for (const auto& node : parsedNodes) {
            if (node.parentId != kNoParent && !data->byId.contains(node.parentId)) {
                return fail(
                    FileStage::Validate,
                    source,
                    "object " + std::to_string(node.id) + " references missing parent ID " +
                        std::to_string(node.parentId));
            }
        }
        std::unordered_map<std::uint64_t, std::uint8_t> color;
        std::unordered_map<std::uint64_t, std::size_t> depth;
        color.reserve(parsedNodes.size());
        depth.reserve(parsedNodes.size());
        for (const auto& node : parsedNodes) {
            if (color[node.id] == 2u) {
                continue;
            }
            std::vector<std::uint64_t> trail;
            std::uint64_t cursor = node.id;
            while (cursor != kNoParent) {
                const std::uint8_t state = color[cursor];
                if (state == 1u) {
                    return fail(
                        FileStage::Validate,
                        source,
                        "hierarchy cycle detected involving object ID " + std::to_string(cursor));
                }
                if (state == 2u) {
                    break;
                }
                color[cursor] = 1u;
                trail.push_back(cursor);
                cursor =
                    data->registry.get<const NodeHierarchyComp>(data->byId.at(cursor)).parentId;
            }
            std::size_t currentDepth = (cursor == kNoParent) ? 0u : (depth.at(cursor) + 1u);
            for (auto it = trail.rbegin(); it != trail.rend(); ++it) {
                if (currentDepth > kMaxHierarchyDepth) {
                    return fail(
                        FileStage::Validate,
                        source,
                        "hierarchy depth exceeds maximum limit of " +
                            std::to_string(kMaxHierarchyDepth));
                }
                depth[*it] = currentDepth;
                color[*it] = 2u;
                ++currentDepth;
            }
        }

        data->dirtyIds.reserve(parsedNodes.size());
        data->traversal.reserve(parsedNodes.size());
        data->children.reserve(parsedNodes.size() + 1);
        data->children.try_emplace(kNoParent);
        for (const auto& node : parsedNodes) {
            data->children.try_emplace(node.id);
            data->registry.emplace<NodeChangeComp>(data->byId.at(node.id));
            data->markChanged(node.id, SceneChangeFlags::Added | SceneChangeFlags::WorldTransform);
        }
        for (const auto& node : parsedNodes) {
            data->children.at(node.parentId).push_back(node.id);
        }
        return StaticScene(std::move(data));
    } catch (const Json::exception& exception) {
        return fail(FileStage::Validate, source, exception.what());
    } catch (const std::invalid_argument& exception) {
        return fail(FileStage::Validate, source, exception.what());
    } catch (const fs::filesystem_error& exception) {
        return fail(FileStage::Validate, source, exception.what());
    }
}

std::expected<SceneChangeBatch, FileError> StaticScene::prepareChanges() const {
    SceneChangeBatch result;
    result.m_owner = m_data->identity;
    result.m_base = m_data->acknowledged;
    result.m_revision = m_data->revision;
    auto ids = m_data->dirtyIds;
    std::ranges::sort(ids);
    result.m_entries.reserve(ids.size());
    for (const auto id : ids) {
        auto matrix = worldMatrix(id);
        if (!matrix) {
            return std::unexpected(matrix.error());
        }
        const auto entity = m_data->findEntity(id);
        result.m_entries.push_back(
            {m_data->readNode(entity),
             m_data->registry.get<NodeChangeComp>(entity).flags,
             *matrix});
    }
    return result;
}
bool StaticScene::canAcknowledgeChanges(const SceneChangeBatch& batch) const noexcept {
    if (!m_data) {
        return false;
    }
    const auto& data = *m_data;
    return batch.m_owner == data.identity && batch.m_base == data.acknowledged &&
           batch.m_base <= batch.m_revision && batch.m_revision <= data.revision;
}
std::expected<void, FileError> StaticScene::acknowledgeChanges(const SceneChangeBatch& batch) {
    auto& data = *m_data;
    if (!canAcknowledgeChanges(batch)) {
        return fail(FileStage::Validate, data.sourcePath, "foreign or stale scene change batch");
    }
    std::erase_if(data.dirtyIds, [&](std::uint64_t id) {
        auto& change = data.registry.get<NodeChangeComp>(data.findEntity(id));
        if (change.revision <= batch.m_revision) {
            change.flags = SceneChangeFlags::None;
            return true;
        }
        return false;
    });
    data.acknowledged = batch.m_revision;
    return {};
}

int StaticScene::sourceVersion() const noexcept {
    return m_data ? m_data->sourceVersion : 1;
}

Camera StaticScene::camera() const {
    return m_data->camera;
}

std::optional<DirectionalLight> StaticScene::directionalLight() const {
    return m_data->directionalLight;
}

std::expected<void, FileError> StaticScene::setDirectionalLight(const DirectionalLight& light) {
    const auto finiteVec = [](const std::array<float, 3>& v) {
        return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
    };
    if (!finiteVec(light.direction) || !finiteVec(light.color) || !std::isfinite(light.intensity)) {
        return fail(FileStage::Validate, m_data->sourcePath, "directional light contains NaN/Inf");
    }
    const float lenSq = light.direction[0] * light.direction[0] +
                        light.direction[1] * light.direction[1] +
                        light.direction[2] * light.direction[2];
    if (lenSq < 1e-8F) {
        return fail(
            FileStage::Validate, m_data->sourcePath, "directional light direction cannot be zero");
    }
    if (light.color[0] < 0.F || light.color[1] < 0.F || light.color[2] < 0.F ||
        light.intensity < 0.F) {
        return fail(
            FileStage::Validate,
            m_data->sourcePath,
            "directional light color and intensity must be non-negative");
    }
    m_data->directionalLight = light;
    return {};
}

void StaticScene::clearDirectionalLight() noexcept {
    if (m_data) {
        m_data->directionalLight.reset();
    }
}

std::vector<Instance> StaticScene::instances() const {
    std::vector<Instance> result;
    const auto view = std::as_const(m_data->registry)
                          .view<const NodeIdComp, const NodeTransformComp, const MeshRenderer>();
    result.reserve(view.size_hint());
    for (const auto entity : view) {
        result.push_back(
            Instance{
                view.get<const NodeIdComp>(entity).id,
                view.get<const MeshRenderer>(entity).asset,
                view.get<const NodeTransformComp>(entity).local});
    }
    std::ranges::sort(result, {}, &Instance::id);
    return result;
}

std::vector<SceneNode> StaticScene::nodes() const {
    std::vector<SceneNode> result;
    result.reserve(m_data->byId.size());
    for (const auto& [id, entity] : m_data->byId) {
        (void)id;
        result.push_back(m_data->readNode(entity));
    }
    std::ranges::sort(result, {}, &SceneNode::id);
    return result;
}

std::optional<SceneNode> StaticScene::findNode(std::uint64_t id) const {
    const entt::entity entity = m_data->findEntity(id);
    if (entity == entt::null) {
        return std::nullopt;
    }
    return m_data->readNode(entity);
}

std::vector<std::uint64_t> StaticScene::childrenOf(std::uint64_t parentId) const {
    std::vector<std::uint64_t> children;
    if (auto it = m_data->children.find(parentId); it != m_data->children.end()) {
        children = it->second;
    }
    std::ranges::sort(children);
    return children;
}

std::expected<std::array<float, 16>, FileError> StaticScene::worldMatrix(std::uint64_t id) const {
    if (m_data->findEntity(id) == entt::null) {
        return fail(
            FileStage::Validate, m_data->sourcePath, "unknown object ID " + std::to_string(id));
    }
    const auto matrix = toArray(m_data->evaluateWorldMatrix(id));
    if (!std::ranges::all_of(matrix, [](float v) { return std::isfinite(v); })) {
        return fail(
            FileStage::Validate,
            m_data->sourcePath,
            "non-finite world matrix for object ID " + std::to_string(id));
    }
    return matrix;
}

std::expected<void, FileError> StaticScene::setName(std::uint64_t id, std::string name) {
    const entt::entity entity = m_data->findEntity(id);
    if (entity == entt::null) {
        return fail(
            FileStage::Validate, m_data->sourcePath, "unknown object ID " + std::to_string(id));
    }
    if (name.find('\0') != std::string::npos) {
        return fail(
            FileStage::Validate, m_data->sourcePath, "node name must not contain NUL bytes");
    }
    if (m_data->registry.get<NodeNameComp>(entity).name == name) {
        return {};
    }
    if (m_data->revision == std::numeric_limits<std::uint64_t>::max()) {
        return fail(FileStage::Validate, m_data->sourcePath, "scene revision exhausted");
    }
    m_data->registry.get<NodeNameComp>(entity).name = std::move(name);
    ++m_data->revision;
    m_data->markChanged(id, SceneChangeFlags::Name);
    return {};
}

std::expected<void, FileError>
StaticScene::setLocalTransform(std::uint64_t id, const Transform& transform) {
    const entt::entity entity = m_data->findEntity(id);
    if (entity == entt::null) {
        return fail(
            FileStage::Validate, m_data->sourcePath, "unknown object ID " + std::to_string(id));
    }
    try {
        validateTransform(transform);
    } catch (const std::invalid_argument& ex) {
        return fail(FileStage::Validate, m_data->sourcePath, ex.what());
    }
    if (m_data->registry.get<NodeTransformComp>(entity).local == transform) {
        return {};
    }
    if (m_data->revision == std::numeric_limits<std::uint64_t>::max()) {
        return fail(FileStage::Validate, m_data->sourcePath, "scene revision exhausted");
    }
    // Guarantee scratch capacity before mutating authoritative transform/revision so dirty
    // propagation cannot fail mid-commit.
    m_data->ensureTraversalCapacity();
    m_data->registry.get<NodeTransformComp>(entity).local = transform;
    ++m_data->revision;
    m_data->markChanged(id, SceneChangeFlags::LocalTransform);
    m_data->markSubtreeDirty(id);
    return {};
}

std::expected<void, FileError>
StaticScene::setParent(std::uint64_t id, std::uint64_t newParentId, ReparentMode mode) {
    const entt::entity entity = m_data->findEntity(id);
    if (entity == entt::null) {
        return fail(
            FileStage::Validate, m_data->sourcePath, "unknown object ID " + std::to_string(id));
    }
    if (auto placement =
            m_data->validateHierarchyPlacement(id, newParentId, m_data->subtreeHeight(id));
        !placement) {
        return std::unexpected(std::move(placement.error()));
    }

    const auto oldParent = m_data->registry.get<NodeHierarchyComp>(entity).parentId;
    auto newLocal = m_data->registry.get<NodeTransformComp>(entity).local;
    if (mode == ReparentMode::KeepWorld) {
        const glm::mat4 oldWorld = m_data->evaluateWorldMatrix(id);
        const glm::mat4 parentWorld =
            (newParentId == kNoParent) ? glm::mat4(1.F) : m_data->evaluateWorldMatrix(newParentId);
        const float det = glm::determinant(parentWorld);
        if (!std::isfinite(det) || std::abs(det) <= 1e-12F) {
            return fail(
                FileStage::Validate,
                m_data->sourcePath,
                "cannot reparent with KeepWorld under a singular parent transform");
        }
        const glm::mat4 newLocalMat = glm::inverse(parentWorld) * oldWorld;
        const auto decomposed = decomposeTrs(newLocalMat);
        if (!decomposed) {
            return fail(FileStage::Validate, m_data->sourcePath, decomposed.error());
        }
        newLocal = *decomposed;
    }
    if (oldParent == newParentId) {
        return {};
    }

    if (m_data->revision == std::numeric_limits<std::uint64_t>::max()) {
        return fail(FileStage::Validate, m_data->sourcePath, "scene revision exhausted");
    }
    // Allocate the new child entry before changing the authoritative hierarchy.
    m_data->children.at(newParentId).push_back(id);
    std::erase(m_data->children.at(oldParent), id);
    auto& local = m_data->registry.get<NodeTransformComp>(entity).local;
    const bool localChanged = local != newLocal;
    local = newLocal;
    m_data->registry.get<NodeHierarchyComp>(entity).parentId = newParentId;
    ++m_data->revision;
    m_data->markChanged(
        id,
        SceneChangeFlags::Hierarchy |
            (localChanged ? SceneChangeFlags::LocalTransform : SceneChangeFlags::None));
    m_data->markSubtreeDirty(id);
    return {};
}

std::expected<void, FileError>
StaticScene::setMeshVisibility(std::uint64_t id, bool visible, bool castShadows) {
    const entt::entity entity = m_data->findEntity(id);
    if (entity == entt::null) {
        return fail(
            FileStage::Validate, m_data->sourcePath, "unknown object ID " + std::to_string(id));
    }
    auto* mesh = m_data->registry.try_get<MeshRenderer>(entity);
    if (mesh == nullptr) {
        return fail(
            FileStage::Validate,
            m_data->sourcePath,
            "object " + std::to_string(id) + " has no MeshRenderer component");
    }
    if (mesh->visible == visible && mesh->castShadows == castShadows) {
        return {};
    }
    if (m_data->revision == std::numeric_limits<std::uint64_t>::max()) {
        return fail(FileStage::Validate, m_data->sourcePath, "scene revision exhausted");
    }
    mesh->visible = visible;
    mesh->castShadows = castShadows;
    ++m_data->revision;
    m_data->markChanged(id, SceneChangeFlags::Visibility);
    return {};
}

std::expected<void, FileError>
StaticScene::setNodeLight(std::uint64_t id, std::optional<LocalLight> light) {
    const entt::entity entity = m_data->findEntity(id);
    if (entity == entt::null) {
        return fail(
            FileStage::Validate, m_data->sourcePath, "unknown object ID " + std::to_string(id));
    }
    auto* existing = m_data->registry.try_get<LocalLight>(entity);
    if (!light.has_value()) {
        if (existing == nullptr) {
            return {};
        }
        if (m_data->revision == std::numeric_limits<std::uint64_t>::max()) {
            return fail(FileStage::Validate, m_data->sourcePath, "scene revision exhausted");
        }
        m_data->registry.remove<LocalLight>(entity);
        ++m_data->revision;
        m_data->markChanged(id, SceneChangeFlags::Light);
        return {};
    }
    if (const auto err = validateLocalLight(*light); err.has_value()) {
        return fail(FileStage::Validate, m_data->sourcePath, *err);
    }
    if (existing != nullptr && *existing == *light) {
        return {};
    }
    if (existing == nullptr && m_data->registry.view<LocalLight>().size() >= kMaxLocalLights) {
        return fail(
            FileStage::Validate,
            m_data->sourcePath,
            "scene exceeds maximum local light count of " + std::to_string(kMaxLocalLights));
    }
    if (m_data->revision == std::numeric_limits<std::uint64_t>::max()) {
        return fail(FileStage::Validate, m_data->sourcePath, "scene revision exhausted");
    }
    m_data->registry.emplace_or_replace<LocalLight>(entity, *light);
    ++m_data->revision;
    m_data->markChanged(id, SceneChangeFlags::Light);
    return {};
}

std::expected<std::uint64_t, FileError> StaticScene::addNode(SceneNode node) {
    if (m_data->byId.size() >= maxInstances) {
        return fail(
            FileStage::Validate, m_data->sourcePath, "scene exceeds maximum instance count");
    }
    if (node.id == 0u) {
        std::uint64_t maxId = 0u;
        for (const auto& [existingId, entity] : m_data->byId) {
            (void)entity;
            maxId = std::max(maxId, existingId);
        }
        if (maxId == std::numeric_limits<std::uint64_t>::max()) {
            return fail(
                FileStage::Validate,
                m_data->sourcePath,
                "automatic object ID exhausted (UINT64_MAX already in use)");
        }
        node.id = maxId + 1u;
    } else if (m_data->byId.contains(node.id)) {
        return fail(
            FileStage::Validate,
            m_data->sourcePath,
            "duplicate object ID " + std::to_string(node.id));
    }
    if (auto placement = m_data->validateHierarchyPlacement(node.id, node.parentId, 0u);
        !placement) {
        return std::unexpected(std::move(placement.error()));
    }
    if (node.name.find('\0') != std::string::npos) {
        return fail(FileStage::Validate, m_data->sourcePath, "node name must not contain NUL");
    }
    try {
        validateTransform(node.localTransform);
    } catch (const std::invalid_argument& ex) {
        return fail(FileStage::Validate, m_data->sourcePath, ex.what());
    }
    if (node.mesh) {
        if (node.mesh->asset.empty() || node.mesh->asset.is_absolute()) {
            return fail(
                FileStage::Validate,
                m_data->sourcePath,
                "mesh asset path must be a non-empty relative path");
        }
        if (node.mesh->materialOverride && !node.mesh->materialOverride->empty()) {
            if (const auto err = validateMaterialOverrides(*node.mesh->materialOverride);
                err.has_value()) {
                return fail(FileStage::Validate, m_data->sourcePath, *err);
            }
        }
    }
    if (node.light) {
        if (const auto err = validateLocalLight(*node.light); err.has_value()) {
            return fail(FileStage::Validate, m_data->sourcePath, *err);
        }
        if (m_data->registry.view<LocalLight>().size() >= kMaxLocalLights) {
            return fail(
                FileStage::Validate,
                m_data->sourcePath,
                "scene exceeds maximum local light count of " + std::to_string(kMaxLocalLights));
        }
    }
    if (m_data->revision == std::numeric_limits<std::uint64_t>::max()) {
        return fail(FileStage::Validate, m_data->sourcePath, "scene revision exhausted");
    }

    // Prepare all container capacities before mutating authoritative scene state.
    const std::size_t nextCount = m_data->byId.size() + 1u;
    const auto growReserve = [](auto& vec, std::size_t needed) {
        if (vec.capacity() < needed) {
            vec.reserve((std::max)(needed, vec.capacity() * 2u));
        }
    };
    growReserve(m_data->dirtyIds, nextCount);
    growReserve(m_data->traversal, nextCount);
    m_data->byId.reserve(nextCount);
    auto& parentChildren = m_data->children[node.parentId];
    growReserve(parentChildren, parentChildren.size() + 1u);

    entt::entity entity = entt::null;
    bool insertedById = false;
    bool insertedChildren = false;
    bool committed = false;
    struct AddNodeRollback {
        Data& data;
        std::uint64_t nodeId;
        entt::entity& entity;
        bool& insertedById;
        bool& insertedChildren;
        bool& committed;
        ~AddNodeRollback() noexcept {
            if (committed) {
                return;
            }
            if (insertedChildren) {
                data.children.erase(nodeId);
            }
            if (insertedById) {
                data.byId.erase(nodeId);
            }
            if (entity != entt::null && data.registry.valid(entity)) {
                data.registry.destroy(entity);
            }
        }
    } rollback{*m_data, node.id, entity, insertedById, insertedChildren, committed};

    entity = m_data->registry.create();
    m_data->registry.emplace<NodeIdComp>(entity, node.id);
    m_data->registry.emplace<NodeNameComp>(entity, node.name);
    m_data->registry.emplace<NodeHierarchyComp>(entity, node.parentId);
    m_data->registry.emplace<NodeTransformComp>(
        entity, NodeTransformComp{node.localTransform, glm::mat4(1.F), true});
    m_data->registry.emplace<NodeChangeComp>(entity);
    if (node.mesh) {
        m_data->registry.emplace<MeshRenderer>(entity, *node.mesh);
    }
    if (node.light) {
        m_data->registry.emplace<LocalLight>(entity, *node.light);
    }
    m_data->byId.emplace(node.id, entity);
    insertedById = true;
    m_data->children.try_emplace(node.id);
    insertedChildren = true;
    parentChildren.push_back(node.id);
    ++m_data->revision;
    m_data->markChanged(node.id, SceneChangeFlags::Added | SceneChangeFlags::WorldTransform);
    committed = true;
    return node.id;
}

std::expected<void, FileError> StaticScene::removeNode(std::uint64_t id) {
    const auto it = m_data->byId.find(id);
    if (it == m_data->byId.end()) {
        return fail(
            FileStage::Validate, m_data->sourcePath, "unknown object ID " + std::to_string(id));
    }
    if (const auto childIt = m_data->children.find(id);
        childIt != m_data->children.end() && !childIt->second.empty()) {
        return fail(
            FileStage::Validate,
            m_data->sourcePath,
            "cannot remove node with children: " + std::to_string(id));
    }
    const auto entity = it->second;
    const std::uint64_t parentId = m_data->registry.get<const NodeHierarchyComp>(entity).parentId;
    if (const auto parentIt = m_data->children.find(parentId); parentIt != m_data->children.end()) {
        auto& siblings = parentIt->second;
        siblings.erase(std::remove(siblings.begin(), siblings.end(), id), siblings.end());
    }
    m_data->dirtyIds.erase(
        std::remove(m_data->dirtyIds.begin(), m_data->dirtyIds.end(), id), m_data->dirtyIds.end());
    m_data->children.erase(id);
    m_data->byId.erase(it);
    m_data->registry.destroy(entity);
    return {};
}

std::optional<MaterialParameterOverrides>
StaticScene::findSharedMaterialOverride(std::string_view assetKey) const {
    const auto it = m_data->sharedMaterialOverrides.find(std::string(assetKey));
    if (it == m_data->sharedMaterialOverrides.end()) {
        return std::nullopt;
    }
    return it->second;
}

const std::map<std::string, MaterialParameterOverrides>&
StaticScene::sharedMaterialOverrides() const noexcept {
    return m_data->sharedMaterialOverrides;
}

std::expected<void, FileError> StaticScene::setSharedMaterialOverride(
    std::string assetKey, std::optional<MaterialParameterOverrides> overrides) {
    if (assetKey.empty() || assetKey.find('\0') != std::string::npos) {
        return fail(
            FileStage::Validate, m_data->sourcePath, "shared material asset key is invalid");
    }
    if (!overrides || overrides->empty()) {
        m_data->sharedMaterialOverrides.erase(assetKey);
        return {};
    }
    if (const auto err = validateMaterialOverrides(*overrides); err.has_value()) {
        return fail(FileStage::Validate, m_data->sourcePath, *err);
    }
    m_data->sharedMaterialOverrides[std::move(assetKey)] = std::move(*overrides);
    return {};
}

std::expected<void, FileError> StaticScene::setNodeMaterialOverride(
    std::uint64_t id, std::optional<MaterialParameterOverrides> overrides) {
    const auto entity = m_data->findEntity(id);
    if (entity == entt::null) {
        return fail(
            FileStage::Validate, m_data->sourcePath, "unknown object ID " + std::to_string(id));
    }
    auto* mesh = m_data->registry.try_get<MeshRenderer>(entity);
    if (mesh == nullptr) {
        return fail(
            FileStage::Validate,
            m_data->sourcePath,
            "object " + std::to_string(id) + " has no MeshRenderer component");
    }
    if (!overrides || overrides->empty()) {
        mesh->materialOverride.reset();
        return {};
    }
    if (const auto err = validateMaterialOverrides(*overrides); err.has_value()) {
        return fail(FileStage::Validate, m_data->sourcePath, *err);
    }
    mesh->materialOverride = std::move(*overrides);
    return {};
}

std::expected<void, FileError> StaticScene::save(const fs::path& destination) const {
    const auto view = camera();
    const auto allNodes = nodes();
    bool needsV2 = !m_data->sharedMaterialOverrides.empty();
    for (const auto& node : allNodes) {
        if (node.parentId != kNoParent || !node.name.empty() || !node.mesh.has_value() ||
            node.light.has_value() || !node.mesh->visible || !node.mesh->castShadows ||
            (node.mesh->materialOverride && !node.mesh->materialOverride->empty())) {
            needsV2 = true;
            break;
        }
    }
    const int outputVersion = needsV2 ? 2 : 1;

    Json objects = Json::array();
    for (const auto& node : allNodes) {
        Json item{
            {"id", node.id},
            {"position", node.localTransform.position},
            {"rotation", node.localTransform.rotation},
            {"scale", node.localTransform.scale}};
        if (outputVersion == 2) {
            if (!node.name.empty()) {
                item["name"] = node.name;
            }
            if (node.parentId != kNoParent) {
                item["parent"] = node.parentId;
            }
        }
        if (node.mesh.has_value()) {
            const auto key = node.mesh->asset.generic_u8string();
            item["asset"] = std::string(key.begin(), key.end());
            if (outputVersion == 2) {
                item["visible"] = node.mesh->visible;
                item["cast_shadows"] = node.mesh->castShadows;
                if (node.mesh->materialOverride && !node.mesh->materialOverride->empty()) {
                    item["material_override"] =
                        writeMaterialOverrides(*node.mesh->materialOverride);
                }
            }
        }
        if (outputVersion == 2 && node.light.has_value()) {
            item["light"] = writeLocalLight(*node.light);
        }
        objects.push_back(std::move(item));
    }
    Json document{
        {"version", outputVersion},
        {"objects", std::move(objects)},
        {"camera",
         {{"position", view.position},
          {"orientation", view.orientation},
          {"fov_y", view.verticalFovRadians},
          {"near", view.nearPlane},
          {"far", view.farPlane}}}};
    if (outputVersion == 2 && !m_data->sharedMaterialOverrides.empty()) {
        Json sharedJson = Json::object();
        for (const auto& [assetKey, ov] : m_data->sharedMaterialOverrides) {
            if (!ov.empty()) {
                sharedJson[assetKey] = writeMaterialOverrides(ov);
            }
        }
        if (!sharedJson.empty()) {
            document["shared_materials"] = std::move(sharedJson);
        }
    }
    if (const auto light = directionalLight()) {
        document["directional_light"] = {
            {"direction", light->direction},
            {"color", light->color},
            {"intensity", light->intensity},
            {"cast_shadows", light->castShadows}};
    }
    auto bytes = document.dump(2) + '\n';
    if (bytes.size() > maxSceneBytes) {
        bytes = document.dump() + '\n';
    }
    if (bytes.size() > maxSceneBytes) {
        return fail(FileStage::Save, destination, "serialized scene exceeds byte limit");
    }
    return saveFile(destination, bytes);
}

} // namespace ar::scene
