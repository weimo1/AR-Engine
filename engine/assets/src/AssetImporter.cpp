#include "assets/AssetImporter.h"
#include <algorithm>
#include <utility>
#include "AssetPath.h"
#include "GltfImporter.h"

namespace ar::assets {
AssetImporter::AssetImporter(std::filesystem::path root, StaticMaterialMode mode)
    : m_root(std::move(root)), m_mode(mode) {}
std::expected<AssetImporter, AssetError>
AssetImporter::create(std::filesystem::path root, StaticMaterialMode mode) {
    std::error_code error;
    auto canonical = std::filesystem::canonical(root, error);
    if (error || !std::filesystem::is_directory(canonical, error) || error) {
        return std::unexpected(AssetError{AssetStage::Resolve, root, "invalid asset root"});
    }
    return AssetImporter(std::move(canonical), mode);
}
std::expected<std::shared_ptr<const MeshAssetBundle>, AssetError>
AssetImporter::loadMesh(const std::filesystem::path& reference) const {
    auto path = detail::resolveAssetPath(m_root, reference);
    if (!path) {
        return std::unexpected(path.error());
    }
    auto decoded = detail::decodeResolvedMesh(m_root, *path, m_mode);
    if (!decoded) {
        return std::unexpected(decoded.error());
    }
    auto bundle = std::make_shared<MeshAssetBundle>();
    bundle->root = m_root;
    auto mesh = std::make_shared<MeshAsset>();
    auto material = std::make_shared<MaterialAsset>();
    const auto logical = path->lexically_relative(m_root);
    mesh->id = {logical, AssetKind::Mesh};
    material->id = {logical, AssetKind::Material};
    mesh->defaultMaterial = material->id;
    mesh->vertices = std::move(decoded->vertices);
    mesh->indices = std::move(decoded->indices);
    mesh->normals = std::move(decoded->normals);
    mesh->tangents = std::move(decoded->tangents);
    mesh->boundsMin = mesh->boundsMax = mesh->vertices.front().position;
    for (const auto& vertex : mesh->vertices) {
        for (std::size_t axis = 0; axis < 3; ++axis) {
            mesh->boundsMin[axis] = (std::min)(mesh->boundsMin[axis], vertex.position[axis]);
            mesh->boundsMax[axis] = (std::max)(mesh->boundsMax[axis], vertex.position[axis]);
        }
    }
    auto addTexture =
        [&](TexturePixels pixels,
            TextureColorSpace color) -> std::expected<MaterialTextureBinding, AssetError> {
        AssetId id{pixels.source.lexically_relative(m_root), AssetKind::Texture};
        auto found =
            std::ranges::find_if(bundle->textures, [&](const auto& t) { return t->id == id; });
        if (found != bundle->textures.end()) {
            if ((*found)->width != pixels.width || (*found)->height != pixels.height ||
                (*found)->rgba != pixels.rgba) {
                return std::unexpected(
                    AssetError{AssetStage::Decode, pixels.source, "texture changed during import"});
            }
        } else {
            auto texture = std::make_shared<TextureAsset>();
            texture->id = id;
            texture->width = pixels.width;
            texture->height = pixels.height;
            texture->rgba = std::move(pixels.rgba);
            bundle->textures.push_back(std::move(texture));
        }
        return MaterialTextureBinding{std::move(id), color};
    };
    auto bind = [&](std::optional<TexturePixels>& pixels,
                    std::optional<MaterialTextureBinding>& target,
                    TextureColorSpace color) -> std::expected<void, AssetError> {
        if (pixels) {
            auto binding = addTexture(std::move(*pixels), color);
            if (!binding) {
                return std::unexpected(binding.error());
            }
            target = std::move(*binding);
        }
        return {};
    };
    if (!decoded->baseColorSource.empty()) {
        auto binding = addTexture(
            TexturePixels{
                decoded->width,
                decoded->height,
                std::move(decoded->rgba),
                std::move(decoded->baseColorSource)},
            TextureColorSpace::Srgb);
        if (!binding) {
            return std::unexpected(binding.error());
        }
        material->baseColor = std::move(*binding);
    }
    auto& old = decoded->material;
    material->baseColorFactor = old.baseColorFactor;
    material->metallicFactor = old.metallicFactor;
    material->roughnessFactor = old.roughnessFactor;
    material->normalScale = old.normalScale;
    material->emissiveFactor = old.emissiveFactor;
    material->occlusionStrength = old.occlusionStrength;
    material->doubleSided = old.doubleSided;
    material->uvScaleOffset = old.uvScaleOffset;
    material->alphaMode = old.alphaMode;
    material->alphaCutoff = old.alphaCutoff;
    if (auto result =
            bind(old.metallicRoughness, material->metallicRoughness, TextureColorSpace::Linear);
        !result) {
        return std::unexpected(result.error());
    }
    if (auto result = bind(old.normalTexture, material->normal, TextureColorSpace::Linear);
        !result) {
        return std::unexpected(result.error());
    }
    if (auto result = bind(old.emissiveTexture, material->emissive, TextureColorSpace::Srgb);
        !result) {
        return std::unexpected(result.error());
    }
    if (auto result = bind(old.occlusionTexture, material->occlusion, TextureColorSpace::Linear);
        !result) {
        return std::unexpected(result.error());
    }
    bundle->mesh = std::move(mesh);
    bundle->material = std::move(material);
    return bundle;
}
std::expected<std::shared_ptr<const EnvironmentAsset>, AssetError> AssetImporter::loadEnvironment(
    const std::filesystem::path& reference, const HdrDecodeLimits& limits) const {
    auto path = detail::resolveAssetPath(m_root, reference, ".hdr");
    if (!path) {
        return std::unexpected(path.error());
    }
    auto image = decodeHdrFile(*path, limits);
    if (!image) {
        return std::unexpected(AssetError{AssetStage::Decode, *path, image.error().message});
    }
    auto result = std::make_shared<EnvironmentAsset>();
    result->root = m_root;
    result->id = {path->lexically_relative(m_root), AssetKind::Environment};
    result->image = std::move(*image);
    return result;
}
} // namespace ar::assets
