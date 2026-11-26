#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ar::scene {

inline constexpr std::uint64_t kNoParent = 0u;
inline constexpr std::size_t kMaxHierarchyDepth = 1024u;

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
};

struct MeshRenderer {
    std::filesystem::path asset;
    bool visible = true;
    bool castShadows = true;
};

struct SceneNode {
    std::uint64_t id = 0u;
    std::uint64_t parentId = kNoParent;
    std::string name;
    Transform localTransform;
    std::optional<MeshRenderer> mesh;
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

    [[nodiscard]] int sourceVersion() const noexcept;
    [[nodiscard]] Camera camera() const;
    [[nodiscard]] std::optional<DirectionalLight> directionalLight() const;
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

private:
    struct Data;
    explicit StaticScene(std::unique_ptr<Data> data);
    std::unique_ptr<Data> m_data;
};

} // namespace ar::scene
