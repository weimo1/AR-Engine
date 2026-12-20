#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ar::scene {

inline constexpr std::uint64_t kNoParent = 0u;
inline constexpr std::size_t kMaxHierarchyDepth = 1024u;
inline constexpr std::size_t kMaxLocalLights = 64u;

enum class FileStage { Read, Parse, Validate, Save };

enum class ReparentMode {
    KeepLocal,
    KeepWorld,
};

struct FileError {
    FileStage stage;
    std::filesystem::path source;
    std::string message;
};

struct Transform {
    std::array<float, 3> position{0.F, 0.F, 0.F};
    std::array<float, 4> rotation{0.F, 0.F, 0.F, 1.F};
    std::array<float, 3> scale{1.F, 1.F, 1.F};
    bool operator==(const Transform&) const = default;
};

enum class AlphaMode : std::uint8_t { Opaque = 0u, Mask = 1u, Blend = 2u };

struct MaterialParameterOverrides {
    std::optional<std::array<float, 4>> baseColorFactor;
    std::optional<float> metallicFactor;
    std::optional<float> roughnessFactor;
    std::optional<std::array<float, 3>> emissiveFactor;
    std::optional<float> normalScale;
    std::optional<float> occlusionStrength;
    std::optional<bool> doubleSided;
    std::optional<std::array<float, 4>> uvScaleOffset;
    std::optional<AlphaMode> alphaMode;
    std::optional<float> alphaCutoff;

    [[nodiscard]] bool empty() const noexcept {
        return !baseColorFactor && !metallicFactor && !roughnessFactor && !emissiveFactor &&
               !normalScale && !occlusionStrength && !doubleSided && !uvScaleOffset && !alphaMode &&
               !alphaCutoff;
    }
    bool operator==(const MaterialParameterOverrides&) const = default;
};

enum class LocalLightKind : std::uint8_t { Point = 0u, Spot = 1u };

// Authoritative punctual light component on a SceneNode (glTF KHR_lights_punctual).
// World position comes from node translation; Spot propagation direction is local -Z transformed by
// the node's world matrix. intensity is in candela (lm/sr); range is finite positive; Spot requires
// 0 <= innerConeRadians < outerConeRadians <= pi/2.
struct LocalLight {
    LocalLightKind kind = LocalLightKind::Point;
    std::array<float, 3> color{1.F, 1.F, 1.F};
    float intensity = 10.F;
    float range = 10.F;
    float innerConeRadians = 0.261799388F; // 15 deg
    float outerConeRadians = 0.523598776F; // 30 deg
    bool enabled = true;

    bool operator==(const LocalLight&) const = default;
};

struct MeshRenderer {
    std::filesystem::path asset;
    bool visible = true;
    bool castShadows = true;
    std::optional<MaterialParameterOverrides> materialOverride;
};

struct SceneNode {
    std::uint64_t id = 0u;
    std::uint64_t parentId = kNoParent;
    std::string name;
    Transform localTransform;
    std::optional<MeshRenderer> mesh;
    std::optional<LocalLight> light;
};

enum class SceneChangeFlags : std::uint32_t {
    None = 0,
    Added = 1u << 0,
    Name = 1u << 1,
    LocalTransform = 1u << 2,
    WorldTransform = 1u << 3,
    Hierarchy = 1u << 4,
    Visibility = 1u << 5,
    Light = 1u << 6,
};
constexpr SceneChangeFlags operator|(SceneChangeFlags a, SceneChangeFlags b) noexcept {
    return static_cast<SceneChangeFlags>(
        static_cast<std::uint32_t>(a) | static_cast<std::uint32_t>(b));
}
constexpr SceneChangeFlags operator&(SceneChangeFlags a, SceneChangeFlags b) noexcept {
    return static_cast<SceneChangeFlags>(
        static_cast<std::uint32_t>(a) & static_cast<std::uint32_t>(b));
}
struct SceneChange {
    SceneNode node;
    SceneChangeFlags flags = SceneChangeFlags::None;
    std::array<float, 16> worldMatrix{};
};
// Owning immutable snapshot. Borrowed entries expire on move/destruction; one consumer per scene.
class SceneChangeBatch {
public:
    SceneChangeBatch() = default;
    SceneChangeBatch(const SceneChangeBatch&) = delete;
    SceneChangeBatch& operator=(const SceneChangeBatch&) = delete;
    SceneChangeBatch(SceneChangeBatch&&) noexcept = default;
    SceneChangeBatch& operator=(SceneChangeBatch&&) noexcept = default;
    [[nodiscard]] std::uint64_t baseRevision() const noexcept {
        return m_base;
    }
    [[nodiscard]] std::uint64_t revision() const noexcept {
        return m_revision;
    }
    [[nodiscard]] std::span<const SceneChange> entries() const noexcept {
        return m_entries;
    }

private:
    friend class StaticScene;
    std::shared_ptr<const void> m_owner;
    std::uint64_t m_base = 0, m_revision = 0;
    std::vector<SceneChange> m_entries;
};

// Flat instance view preserved for backwards compatibility with v1 callers.
struct Instance {
    std::uint64_t id;
    std::filesystem::path asset;
    Transform transform;
};

struct Camera {
    std::array<float, 3> position;
    std::array<float, 4> orientation;
    float verticalFovRadians;
    float nearPlane;
    float farPlane;
};

struct DirectionalLight {
    std::array<float, 3> direction{-0.4F, -0.85F, -0.35F};
    std::array<float, 3> color{1.F, 1.F, 1.F};
    float intensity = 6.0F;
    bool castShadows = true;

    bool operator==(const DirectionalLight&) const = default;
};

class StaticScene {
public:
    static std::expected<StaticScene, FileError> load(const std::filesystem::path& source);
    std::expected<void, FileError> save(const std::filesystem::path& destination) const;

    ~StaticScene();
    StaticScene(StaticScene&&) noexcept;
    StaticScene& operator=(StaticScene&&) noexcept;

    // Owner-thread prepare does not consume; acknowledge only after the downstream accepts.
    [[nodiscard]] std::expected<SceneChangeBatch, FileError> prepareChanges() const;
    [[nodiscard]] bool canAcknowledgeChanges(const SceneChangeBatch& batch) const noexcept;
    [[nodiscard]] std::expected<void, FileError> acknowledgeChanges(const SceneChangeBatch&);

    [[nodiscard]] int sourceVersion() const noexcept;
    [[nodiscard]] Camera camera() const;
    [[nodiscard]] std::optional<DirectionalLight> directionalLight() const;
    [[nodiscard]] std::expected<void, FileError> setDirectionalLight(const DirectionalLight& light);
    void clearDirectionalLight() noexcept;
    [[nodiscard]] std::vector<Instance> instances() const;

    [[nodiscard]] std::vector<SceneNode> nodes() const;
    [[nodiscard]] std::optional<SceneNode> findNode(std::uint64_t id) const;
    [[nodiscard]] std::vector<std::uint64_t> childrenOf(std::uint64_t parentId) const;
    [[nodiscard]] std::expected<std::array<float, 16>, FileError>
    worldMatrix(std::uint64_t id) const;

    [[nodiscard]] std::expected<void, FileError> setName(std::uint64_t id, std::string name);
    [[nodiscard]] std::expected<void, FileError>
    setLocalTransform(std::uint64_t id, const Transform& transform);
    [[nodiscard]] std::expected<void, FileError> setParent(
        std::uint64_t id, std::uint64_t newParentId, ReparentMode mode = ReparentMode::KeepLocal);
    [[nodiscard]] std::expected<void, FileError>
    setMeshVisibility(std::uint64_t id, bool visible, bool castShadows);
    [[nodiscard]] std::expected<void, FileError>
    setNodeLight(std::uint64_t id, std::optional<LocalLight> light);
    [[nodiscard]] std::expected<std::uint64_t, FileError> addNode(SceneNode node);
    [[nodiscard]] std::expected<void, FileError> removeNode(std::uint64_t id);

    [[nodiscard]] std::optional<MaterialParameterOverrides>
    findSharedMaterialOverride(std::string_view assetKey) const;
    [[nodiscard]] const std::map<std::string, MaterialParameterOverrides>&
    sharedMaterialOverrides() const noexcept;
    [[nodiscard]] std::expected<void, FileError> setSharedMaterialOverride(
        std::string assetKey, std::optional<MaterialParameterOverrides> overrides);
    [[nodiscard]] std::expected<void, FileError>
    setNodeMaterialOverride(std::uint64_t id, std::optional<MaterialParameterOverrides> overrides);

private:
    struct Data;
    explicit StaticScene(std::unique_ptr<Data> data);
    std::unique_ptr<Data> m_data;
};

} // namespace ar::scene
