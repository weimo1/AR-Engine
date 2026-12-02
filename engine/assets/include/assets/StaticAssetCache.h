#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ar::assets {

struct StaticVertex {
    std::array<float, 3> position;
    std::array<float, 2> uv;
    bool operator==(const StaticVertex&) const = default;
};

struct TexturePixels {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;
    std::filesystem::path source;
    bool operator==(const TexturePixels&) const = default;
};

struct OpaqueMaterial {
    std::array<float, 4> baseColorFactor{1.F, 1.F, 1.F, 1.F};
    float metallicFactor = 1.F;
    float roughnessFactor = 1.F;
    // Raw linear data. G is roughness, B is metallic.
    std::optional<TexturePixels> metallicRoughness;

    // E1a extended PBR inputs; defaults reproduce P3c/showroom lighting identically.
    // Linear tangent-space normal map.
    std::optional<TexturePixels> normalTexture;
    float normalScale = 1.F;
    // sRGB emissive texture modulated by linear emissiveFactor.
    std::optional<TexturePixels> emissiveTexture;
    std::array<float, 3> emissiveFactor{0.F, 0.F, 0.F};
    // Linear occlusion texture (R channel).
    std::optional<TexturePixels> occlusionTexture;
    float occlusionStrength = 1.F;
    bool doubleSided = false;
    // Shared TEXCOORD_0 transform: (scaleU, scaleV, offsetU, offsetV).
    std::array<float, 4> uvScaleOffset{1.F, 1.F, 0.F, 0.F};
    float alphaCutoff = 0.5F;
    bool operator==(const OpaqueMaterial&) const = default;
};

struct StaticMesh {
    std::vector<StaticVertex> vertices;
    std::vector<std::uint32_t> indices;
    // In opaque mode, empty means that the geometry stage supplies a face normal.
    std::vector<std::array<float, 3>> normals;
    // Optional per-vertex orthogonal unit tangents (xyz = tangent, w = bitangent handedness +-1).
    // Populated from glTF TANGENT or generated deterministically when normalTexture is present.
    std::vector<std::array<float, 4>> tangents;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;
    // Empty for the opaque mode's implicit white texture.
    std::filesystem::path baseColorSource;
    OpaqueMaterial material;
    bool operator==(const StaticMesh&) const = default;
};

enum class AssetStage { Resolve, Read, Parse, Geometry, Decode, Material };
enum class StaticMaterialMode { BaseColorOnly, Opaque };

struct AssetError {
    AssetStage stage;
    std::filesystem::path source;
    std::string message;
};

class StaticAssetCache {
public:
    explicit StaticAssetCache(
        std::filesystem::path root,
        StaticMaterialMode materialMode = StaticMaterialMode::BaseColorOnly);
    std::expected<std::shared_ptr<const StaticMesh>, AssetError>
    load(const std::filesystem::path& reference);

private:
    std::filesystem::path m_root;
    StaticMaterialMode m_materialMode;
    std::map<std::filesystem::path, std::shared_ptr<const StaticMesh>> m_meshes;
};

} // namespace ar::assets
