#include "assets/StaticAssetCache.h"

#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <span>
#include <utility>

#include <fastgltf/core.hpp>
#include <stb_image.h>

#include "TangentSpace.h"
#include "AssetPath.h"
#include "GltfImporter.h"

namespace ar::assets {
namespace {
namespace fs = std::filesystem;

constexpr std::size_t maxGltfBytes = 4 * 1024 * 1024;
constexpr std::size_t maxExternalBytes = 64 * 1024 * 1024;
constexpr std::size_t maxElements = 1024 * 1024;
constexpr int maxImageDimension = 4096;
static_assert(std::endian::native == std::endian::little && sizeof(float) == 4);

std::unexpected<AssetError> failure(AssetStage stage, const fs::path& source, std::string message) {
    return std::unexpected(AssetError{stage, source, std::move(message)});
}

std::expected<fs::path, AssetError>
resolve(const fs::path& root, const fs::path& directory, const fs::path& reference) {
    const auto& native = reference.native();
    if (reference.empty() || reference.has_root_path() ||
        native.find(static_cast<fs::path::value_type>(':')) != fs::path::string_type::npos ||
        native.find(fs::path::value_type{}) != fs::path::string_type::npos) {
        return failure(AssetStage::Resolve, reference, "expected a local relative asset path");
    }
    std::error_code error;
    auto path = fs::weakly_canonical(directory / reference, error);
    if (error) {
        return failure(AssetStage::Resolve, reference, "could not resolve asset path");
    }
    const auto relative = path.lexically_relative(root);
    if (relative.empty() || relative == "." || *relative.begin() == "..") {
        return failure(AssetStage::Resolve, reference, "asset path is outside its root");
    }
    return path;
}

std::expected<fs::path, AssetError> resolveExternal(
    const fs::path& root,
    const fs::path& model,
    const fastgltf::DataSource& source,
    const fs::path& extension) {
    const auto* uri = std::get_if<fastgltf::sources::URI>(&source);
    if (!uri || !uri->uri.isLocalPath() || uri->fileByteOffset != 0) {
        return failure(AssetStage::Resolve, model, "expected an external file URI");
    }
    const auto reference = uri->uri.fspath();
    if (reference.extension() != extension) {
        return failure(AssetStage::Resolve, reference, "unsupported external file extension");
    }
    return resolve(root, model.parent_path(), reference);
}

std::expected<std::vector<std::byte>, AssetError>
readFile(const fs::path& file, std::size_t limit) {
    std::error_code error;
    if (!fs::is_regular_file(file, error)) {
        return failure(AssetStage::Read, file, "asset file is missing or is not a regular file");
    }
    std::ifstream stream(file, std::ios::binary | std::ios::ate);
    const auto end = stream.tellg();
    if (end < 0 || static_cast<std::uintmax_t>(end) > limit) {
        return failure(
            AssetStage::Read, file, "could not read asset size or file exceeds byte limit");
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(end));
    stream.seekg(0);
    if (!stream.read(
            reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        return failure(AssetStage::Read, file, "asset read did not complete");
    }
    return bytes;
}

bool identityNode(const fastgltf::Node& node) {
    const auto* trs = std::get_if<fastgltf::TRS>(&node.transform);
    return trs && trs->translation == fastgltf::math::fvec3(0.F) &&
           trs->rotation == fastgltf::math::fquat(0.F, 0.F, 0.F, 1.F) &&
           trs->scale == fastgltf::math::fvec3(1.F) && node.children.empty() && !node.skinIndex &&
           !node.cameraIndex && node.meshIndex && *node.meshIndex == 0;
}

std::span<const std::byte> elements(
    const fastgltf::Asset& asset,
    const fastgltf::Accessor& accessor,
    std::span<const std::byte> buffer,
    std::size_t elementSize,
    std::size_t alignment,
    std::size_t limit = maxElements) {
    if (!accessor.bufferViewIndex || *accessor.bufferViewIndex >= asset.bufferViews.size() ||
        accessor.normalized || accessor.sparse || accessor.count == 0 || accessor.count > limit) {
        return {};
    }
    const auto& view = asset.bufferViews[*accessor.bufferViewIndex];
    if (view.bufferIndex != 0 || view.byteStride || view.byteOffset > buffer.size() ||
        view.byteLength > buffer.size() - view.byteOffset ||
        accessor.byteOffset > view.byteLength ||
        accessor.count > (view.byteLength - accessor.byteOffset) / elementSize ||
        accessor.byteOffset % alignment != 0 || view.byteOffset % alignment != 0) {
        return {};
    }
    return buffer.subspan(view.byteOffset + accessor.byteOffset, accessor.count * elementSize);
}

std::expected<void, AssetError> loadGeometry(
    StaticMesh& mesh,
    const fastgltf::Asset& asset,
    const fastgltf::Primitive& primitive,
    std::span<const std::byte> buffer,
    const fs::path& path,
    StaticMaterialMode mode) {
    const auto positionAttr = primitive.findAttribute("POSITION");
    const auto uvAttr = primitive.findAttribute("TEXCOORD_0");
    if (!primitive.indicesAccessor || positionAttr == primitive.attributes.end() ||
        uvAttr == primitive.attributes.end() ||
        *primitive.indicesAccessor >= asset.accessors.size() ||
        positionAttr->accessorIndex >= asset.accessors.size() ||
        uvAttr->accessorIndex >= asset.accessors.size()) {
        return failure(AssetStage::Geometry, path, "missing position, UV or index accessor");
    }
    const auto& positions = asset.accessors[positionAttr->accessorIndex];
    const auto& uvs = asset.accessors[uvAttr->accessorIndex];
    const auto& indices = asset.accessors[*primitive.indicesAccessor];
    using enum fastgltf::ComponentType;
    if (positions.type != fastgltf::AccessorType::Vec3 || positions.componentType != Float ||
        uvs.type != fastgltf::AccessorType::Vec2 || uvs.componentType != Float ||
        positions.count != uvs.count || indices.type != fastgltf::AccessorType::Scalar ||
        indices.count % 3 != 0 ||
        (indices.componentType != UnsignedByte && indices.componentType != UnsignedShort &&
         indices.componentType != UnsignedInt)) {
        return failure(AssetStage::Geometry, path, "unsupported position, UV or index layout");
    }
    const auto indexWidth = fastgltf::getComponentByteSize(indices.componentType);
    constexpr std::size_t positionWidth = 3 * sizeof(float);
    constexpr std::size_t uvWidth = 2 * sizeof(float);
    const auto positionBytes = elements(asset, positions, buffer, positionWidth, sizeof(float));
    const auto uvBytes = elements(asset, uvs, buffer, uvWidth, sizeof(float));
    const auto indexBytes =
        elements(asset, indices, buffer, indexWidth, indexWidth, 4 * maxElements);
    if (positionBytes.empty() || uvBytes.empty() || indexBytes.empty()) {
        return failure(AssetStage::Geometry, path, "accessor layout or buffer bounds are invalid");
    }
    mesh.vertices.resize(positions.count);
    for (std::size_t i = 0; i < positions.count; ++i) {
        auto& vertex = mesh.vertices[i];
        std::memcpy(
            vertex.position.data(), positionBytes.data() + i * positionWidth, positionWidth);
        std::memcpy(vertex.uv.data(), uvBytes.data() + i * uvWidth, uvWidth);
        for (const float coordinate : vertex.position) {
            if (!std::isfinite(coordinate)) {
                return failure(AssetStage::Geometry, path, "non-finite vertex position");
            }
        }
        for (const float coordinate : vertex.uv) {
            if (!std::isfinite(coordinate)) {
                return failure(AssetStage::Geometry, path, "non-finite vertex UV");
            }
        }
    }
    mesh.indices.resize(indices.count);
    for (std::size_t i = 0; i < indices.count; ++i) {
        std::memcpy(&mesh.indices[i], indexBytes.data() + i * indexWidth, indexWidth);
        if (mesh.indices[i] >= mesh.vertices.size()) {
            return failure(AssetStage::Geometry, path, "index exceeds vertex range");
        }
    }
    if (mode == StaticMaterialMode::Opaque) {
        const auto attribute = primitive.findAttribute("NORMAL");
        if (attribute != primitive.attributes.end()) {
            if (attribute->accessorIndex >= asset.accessors.size()) {
                return failure(AssetStage::Geometry, path, "invalid NORMAL accessor reference");
            }
            const auto& normal = asset.accessors[attribute->accessorIndex];
            if (normal.type != fastgltf::AccessorType::Vec3 || normal.componentType != Float ||
                normal.count != positions.count) {
                return failure(AssetStage::Geometry, path, "NORMAL must be FLOAT VEC3 per vertex");
            }
            const auto bytes = elements(asset, normal, buffer, positionWidth, sizeof(float));
            if (bytes.empty()) {
                return failure(
                    AssetStage::Geometry, path, "NORMAL layout or buffer bounds are invalid");
            }
            mesh.normals.resize(normal.count);
            for (std::size_t i = 0; i < normal.count; ++i) {
                auto& value = mesh.normals[i];
                std::memcpy(value.data(), bytes.data() + i * positionWidth, positionWidth);
                const double length = std::hypot(
                    static_cast<double>(value[0]),
                    static_cast<double>(value[1]),
                    static_cast<double>(value[2]));
                if (!std::isfinite(length) || std::abs(length - 1.0) > 0.001) {
                    return failure(
                        AssetStage::Geometry, path, "NORMAL must have finite unit length");
                }
            }
        }
        const auto tangentAttr = primitive.findAttribute("TANGENT");
        if (tangentAttr != primitive.attributes.end()) {
            if (tangentAttr->accessorIndex >= asset.accessors.size()) {
                return failure(AssetStage::Geometry, path, "invalid TANGENT accessor reference");
            }
            const auto& tangent = asset.accessors[tangentAttr->accessorIndex];
            if (tangent.type != fastgltf::AccessorType::Vec4 || tangent.componentType != Float ||
                tangent.count != positions.count) {
                return failure(AssetStage::Geometry, path, "TANGENT must be FLOAT VEC4 per vertex");
            }
            constexpr std::size_t tangentWidth = 4u * sizeof(float);
            const auto bytes = elements(asset, tangent, buffer, tangentWidth, sizeof(float));
            if (bytes.empty()) {
                return failure(
                    AssetStage::Geometry, path, "TANGENT layout or buffer bounds are invalid");
            }
            mesh.tangents.resize(tangent.count);
            for (std::size_t i = 0; i < tangent.count; ++i) {
                auto& value = mesh.tangents[i];
                std::memcpy(value.data(), bytes.data() + i * tangentWidth, tangentWidth);
                const double length = std::hypot(
                    static_cast<double>(value[0]),
                    static_cast<double>(value[1]),
                    static_cast<double>(value[2]));
                const double absW = std::abs(static_cast<double>(value[3]));
                if (!std::isfinite(length) || std::abs(length - 1.0) > 0.005 ||
                    !std::isfinite(absW) || std::abs(absW - 1.0) > 0.001) {
                    return failure(
                        AssetStage::Geometry,
                        path,
                        "TANGENT must have finite unit xyz and +-1 handedness w");
                }
            }
        }
    }
    return {};
}

std::expected<TexturePixels, AssetError> decodePng(const fs::path& path) {
    auto bytes = readFile(path, maxExternalBytes);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    const auto* data = reinterpret_cast<const stbi_uc*>(bytes->data());
    const auto size = static_cast<int>(bytes->size());
    int width = 0;
    int height = 0;
    int channels = 0;
    if (bytes->empty() || !stbi_info_from_memory(data, size, &width, &height, &channels) ||
        width <= 0 || height <= 0 || width > maxImageDimension || height > maxImageDimension) {
        return failure(AssetStage::Decode, path, "invalid PNG header or dimensions");
    }
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> image(
        stbi_load_from_memory(data, size, &width, &height, &channels, STBI_rgb_alpha),
        stbi_image_free);
    if (!image) {
        return failure(AssetStage::Decode, path, "could not decode PNG pixels");
    }
    return TexturePixels{
        static_cast<std::uint32_t>(width),
        static_cast<std::uint32_t>(height),
        {image.get(), image.get() + static_cast<std::size_t>(width) * height * 4},
        path};
}

struct ResolvedTextureInfo {
    fs::path path;
    std::array<float, 4> uvScaleOffset{1.F, 1.F, 0.F, 0.F};
    bool hasTransform = false;
};

std::expected<ResolvedTextureInfo, AssetError> resolveTexture(
    const fs::path& root,
    const fs::path& model,
    const fastgltf::Asset& asset,
    const fastgltf::TextureInfo& info,
    const char* role) {
    if (info.texCoordIndex != 0 || info.textureIndex >= asset.textures.size()) {
        return failure(
            AssetStage::Decode, model, std::string(role) + " requires a valid TEXCOORD_0 texture");
    }
    ResolvedTextureInfo resolved{};
    if (info.transform) {
        const auto& tr = *info.transform;
        if (tr.texCoordIndex && *tr.texCoordIndex != 0u) {
            return failure(
                AssetStage::Material,
                model,
                std::string(role) + " KHR_texture_transform requires TEXCOORD_0");
        }
        if (!std::isfinite(tr.rotation) || std::abs(tr.rotation) > 1e-6) {
            return failure(
                AssetStage::Material,
                model,
                std::string(role) + " KHR_texture_transform rotation is unsupported in E1a");
        }
        if (!std::isfinite(tr.uvScale[0]) || !std::isfinite(tr.uvScale[1]) ||
            !std::isfinite(tr.uvOffset[0]) || !std::isfinite(tr.uvOffset[1]) ||
            tr.uvScale[0] == 0.F || tr.uvScale[1] == 0.F) {
            return failure(
                AssetStage::Material,
                model,
                std::string(role) +
                    " KHR_texture_transform scale and offset must be finite with non-zero scale");
        }
        resolved.uvScaleOffset = {
            static_cast<float>(tr.uvScale[0]),
            static_cast<float>(tr.uvScale[1]),
            static_cast<float>(tr.uvOffset[0]),
            static_cast<float>(tr.uvOffset[1])};
        resolved.hasTransform = true;
    }
    const auto& texture = asset.textures[info.textureIndex];
    if (!texture.imageIndex || *texture.imageIndex >= asset.images.size()) {
        return failure(
            AssetStage::Decode, model, std::string(role) + " image reference is invalid");
    }
    auto extPath = resolveExternal(root, model, asset.images[*texture.imageIndex].data, ".png");
    if (!extPath) {
        return std::unexpected(std::move(extPath.error()));
    }
    resolved.path = std::move(*extPath);
    return resolved;
}

bool sameUvTransform(const std::array<float, 4>& a, const std::array<float, 4>& b) noexcept {
    for (std::size_t i = 0u; i < 4u; ++i) {
        if (std::abs(a[i] - b[i]) > 1e-5F) {
            return false;
        }
    }
    return true;
}

std::expected<void, AssetError>
readFactors(OpaqueMaterial& target, const fastgltf::Material& material, const fs::path& model) {
    switch (material.alphaMode) {
    case fastgltf::AlphaMode::Opaque:
        target.alphaMode = AlphaMode::Opaque;
        break;
    case fastgltf::AlphaMode::Mask:
        target.alphaMode = AlphaMode::Mask;
        break;
    case fastgltf::AlphaMode::Blend:
        target.alphaMode = AlphaMode::Blend;
        break;
    default:
        return failure(
            AssetStage::Material,
            model,
            "static PBR material supports opaque, mask, and blend alpha modes");
    }
    const auto& pbr = material.pbrData;
    const auto validUnit = [](fastgltf::num value) {
        return std::isfinite(value) && value >= 0 && value <= 1;
    };
    for (std::size_t i = 0; i < target.baseColorFactor.size(); ++i) {
        if (!validUnit(pbr.baseColorFactor[i])) {
            return failure(
                AssetStage::Material, model, "base color factor must be finite and within [0, 1]");
        }
        target.baseColorFactor[i] = static_cast<float>(pbr.baseColorFactor[i]);
    }
    if (!validUnit(pbr.metallicFactor) || !validUnit(pbr.roughnessFactor)) {
        return failure(
            AssetStage::Material,
            model,
            "metallic and roughness factors must be finite and within [0, 1]");
    }
    target.metallicFactor = static_cast<float>(pbr.metallicFactor);
    target.roughnessFactor = static_cast<float>(pbr.roughnessFactor);

    const float emissiveStrength = static_cast<float>(material.emissiveStrength);
    if (!std::isfinite(emissiveStrength) || emissiveStrength < 0.F || emissiveStrength > 65504.F) {
        return failure(
            AssetStage::Material, model, "emissiveStrength must be finite and in [0, 65504]");
    }
    for (std::size_t i = 0u; i < target.emissiveFactor.size(); ++i) {
        if (!validUnit(material.emissiveFactor[i])) {
            return failure(
                AssetStage::Material, model, "emissiveFactor must be finite and within [0, 1]");
        }
        const float scaled = static_cast<float>(material.emissiveFactor[i]) * emissiveStrength;
        if (!std::isfinite(scaled) || scaled > 65504.F) {
            return failure(
                AssetStage::Material, model, "scaled emissiveFactor exceeds FP16 finite range");
        }
        target.emissiveFactor[i] = scaled;
    }

    if (material.normalTexture) {
        const float scale = static_cast<float>(material.normalTexture->scale);
        if (!std::isfinite(scale) || scale < 0.F || scale > 8.F) {
            return failure(
                AssetStage::Material, model, "normalTexture.scale must be finite and in [0, 8]");
        }
        target.normalScale = scale;
    }
    if (material.occlusionTexture) {
        const float strength = static_cast<float>(material.occlusionTexture->strength);
        if (!std::isfinite(strength) || strength < 0.F || strength > 1.F) {
            return failure(
                AssetStage::Material,
                model,
                "occlusionTexture.strength must be finite and in [0, 1]");
        }
        target.occlusionStrength = strength;
    }
    target.doubleSided = material.doubleSided;
    const float alphaCutoff = static_cast<float>(material.alphaCutoff);
    if (!std::isfinite(alphaCutoff) || alphaCutoff < 0.F) {
        return failure(AssetStage::Material, model, "alphaCutoff must be finite and non-negative");
    }
    target.alphaCutoff = alphaCutoff;
    return {};
}

bool isSupportedGltfExtension(std::string_view ext) noexcept {
    return ext == fastgltf::extensions::KHR_texture_transform ||
           ext == fastgltf::extensions::KHR_materials_emissive_strength;
}

std::expected<StaticMesh, AssetError>
loadMesh(const fs::path& root, const fs::path& model, StaticMaterialMode mode) {
    auto json = readFile(model, maxGltfBytes);
    if (!json) {
        return std::unexpected(json.error());
    }
    if (json->empty()) {
        return failure(AssetStage::Parse, model, "empty glTF document");
    }
    auto data = fastgltf::GltfDataBuffer::FromBytes(json->data(), json->size());
    if (data.error() != fastgltf::Error::None) {
        return failure(
            AssetStage::Parse, model, std::string(fastgltf::getErrorMessage(data.error())));
    }
    fastgltf::Parser parser(
        fastgltf::Extensions::KHR_texture_transform |
        fastgltf::Extensions::KHR_materials_emissive_strength);
    // Keep external sources as URIs so they pass root checks before any reads.
    auto parsed = parser.loadGltfJson(data.get(), model.parent_path());
    if (parsed.error() != fastgltf::Error::None) {
        return failure(
            AssetStage::Parse, model, std::string(fastgltf::getErrorMessage(parsed.error())));
    }
    const auto& asset = parsed.get();
    for (const auto& ext : asset.extensionsRequired) {
        if (!isSupportedGltfExtension(ext)) {
            return failure(
                AssetStage::Parse,
                model,
                "unsupported required glTF extension: " + std::string(ext));
        }
    }
    for (const auto& ext : asset.extensionsUsed) {
        if (!isSupportedGltfExtension(ext)) {
            return failure(
                AssetStage::Parse, model, "unsupported glTF extension: " + std::string(ext));
        }
    }
    if (asset.scenes.size() != 1 || !asset.defaultScene || *asset.defaultScene != 0 ||
        asset.scenes.front().nodeIndices.size() != 1 ||
        asset.scenes.front().nodeIndices.front() != 0 || asset.nodes.size() != 1 ||
        !identityNode(asset.nodes.front()) || asset.meshes.size() != 1 ||
        asset.meshes.front().primitives.size() != 1 || !asset.animations.empty() ||
        !asset.skins.empty() || !asset.nodes.front().weights.empty() ||
        !asset.meshes.front().weights.empty() || asset.buffers.size() != 1) {
        return failure(
            AssetStage::Geometry, model, "unsupported static scene, node or mesh layout");
    }
    const auto& primitive = asset.meshes.front().primitives.front();
    if (primitive.type != fastgltf::PrimitiveType::Triangles || !primitive.targets.empty()) {
        return failure(AssetStage::Geometry, model, "expected TRIANGLES without morph targets");
    }
    if (primitive.materialIndex && *primitive.materialIndex >= asset.materials.size()) {
        return failure(AssetStage::Material, model, "primitive material index is invalid");
    }
    const auto* material =
        primitive.materialIndex ? &asset.materials[*primitive.materialIndex] : nullptr;
    if (mode == StaticMaterialMode::BaseColorOnly &&
        (!material || !material->pbrData.baseColorTexture)) {
        return failure(
            AssetStage::Decode, model, "base-color texture is required for this loading mode");
    }
    StaticMesh mesh;
    if (mode == StaticMaterialMode::Opaque && material) {
        if (auto factors = readFactors(mesh.material, *material, model); !factors) {
            return std::unexpected(factors.error());
        }
    }
    std::optional<ResolvedTextureInfo> baseInfo;
    std::optional<ResolvedTextureInfo> mrInfo;
    std::optional<ResolvedTextureInfo> normalInfo;
    std::optional<ResolvedTextureInfo> emissiveInfo;
    std::optional<ResolvedTextureInfo> occlusionInfo;

    if (material && material->pbrData.baseColorTexture) {
        auto resolved =
            resolveTexture(root, model, asset, *material->pbrData.baseColorTexture, "base color");
        if (!resolved) {
            return std::unexpected(std::move(resolved.error()));
        }
        baseInfo = std::move(*resolved);
    }
    if (mode == StaticMaterialMode::Opaque && material) {
        if (material->pbrData.metallicRoughnessTexture) {
            auto resolved = resolveTexture(
                root,
                model,
                asset,
                *material->pbrData.metallicRoughnessTexture,
                "metallic roughness");
            if (!resolved) {
                return std::unexpected(std::move(resolved.error()));
            }
            mrInfo = std::move(*resolved);
        }
        if (material->normalTexture) {
            auto resolved = resolveTexture(root, model, asset, *material->normalTexture, "normal");
            if (!resolved) {
                return std::unexpected(std::move(resolved.error()));
            }
            normalInfo = std::move(*resolved);
        }
        if (material->emissiveTexture) {
            auto resolved =
                resolveTexture(root, model, asset, *material->emissiveTexture, "emissive");
            if (!resolved) {
                return std::unexpected(std::move(resolved.error()));
            }
            emissiveInfo = std::move(*resolved);
        }
        if (material->occlusionTexture) {
            auto resolved =
                resolveTexture(root, model, asset, *material->occlusionTexture, "occlusion");
            if (!resolved) {
                return std::unexpected(std::move(resolved.error()));
            }
            occlusionInfo = std::move(*resolved);
        }

        // E1a supports one shared TEXCOORD_0 scale/offset across all textures of a material; reject
        // inconsistent per-texture UV transforms rather than silently sampling wrong coordinates.
        std::optional<std::array<float, 4>> agreedTransform;
        for (const auto* tex : {&baseInfo, &mrInfo, &normalInfo, &emissiveInfo, &occlusionInfo}) {
            if (!tex->has_value()) {
                continue;
            }
            const auto& effective = (*tex)->uvScaleOffset;
            if (!agreedTransform) {
                agreedTransform = effective;
            } else if (!sameUvTransform(*agreedTransform, effective)) {
                return failure(
                    AssetStage::Material,
                    model,
                    "per-texture KHR_texture_transform mismatch; E1a requires a shared UV "
                    "scale/offset across all maps on a material");
            }
        }
        if (agreedTransform) {
            mesh.material.uvScaleOffset = *agreedTransform;
        }
    }

    const auto& source = asset.buffers.front();
    auto bin = resolveExternal(root, model, source.data, ".bin");
    if (!bin) {
        return std::unexpected(bin.error());
    }
    auto bytes = readFile(*bin, maxExternalBytes);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    if (source.byteLength > bytes->size()) {
        return failure(AssetStage::Geometry, *bin, "buffer is shorter than its declared length");
    }
    if (auto geometry = loadGeometry(
            mesh, asset, primitive, std::span(*bytes).first(source.byteLength), model, mode);
        !geometry) {
        return std::unexpected(geometry.error());
    }

    // Deduplicate PNG decoding within one material load (e.g. shared ORM metallicRoughness + AO).
    std::map<fs::path, TexturePixels> decodedByPath;
    const auto fetchPng = [&](const fs::path& pngPath) -> std::expected<TexturePixels, AssetError> {
        if (const auto it = decodedByPath.find(pngPath); it != decodedByPath.end()) {
            return it->second;
        }
        auto decoded = decodePng(pngPath);
        if (!decoded) {
            return std::unexpected(std::move(decoded.error()));
        }
        decodedByPath.emplace(pngPath, *decoded);
        return decoded;
    };

    TexturePixels base{1, 1, {255, 255, 255, 255}, {}};
    if (baseInfo) {
        auto decoded = fetchPng(baseInfo->path);
        if (!decoded) {
            return std::unexpected(std::move(decoded.error()));
        }
        base = std::move(*decoded);
    }
    if (mrInfo) {
        auto decoded = fetchPng(mrInfo->path);
        if (!decoded) {
            return std::unexpected(std::move(decoded.error()));
        }
        mesh.material.metallicRoughness = std::move(*decoded);
    }
    if (normalInfo) {
        auto decoded = fetchPng(normalInfo->path);
        if (!decoded) {
            return std::unexpected(std::move(decoded.error()));
        }
        mesh.material.normalTexture = std::move(*decoded);
    }
    if (emissiveInfo) {
        auto decoded = fetchPng(emissiveInfo->path);
        if (!decoded) {
            return std::unexpected(std::move(decoded.error()));
        }
        mesh.material.emissiveTexture = std::move(*decoded);
    }
    if (occlusionInfo) {
        auto decoded = fetchPng(occlusionInfo->path);
        if (!decoded) {
            return std::unexpected(std::move(decoded.error()));
        }
        mesh.material.occlusionTexture = std::move(*decoded);
    }

    mesh.width = base.width;
    mesh.height = base.height;
    mesh.rgba = std::move(base.rgba);
    mesh.baseColorSource = std::move(base.source);

    // Generate deterministic orthogonal tangents when a normal map is present without glTF TANGENT.
    if (mode == StaticMaterialMode::Opaque && mesh.material.normalTexture.has_value() &&
        mesh.tangents.empty()) {
        if (auto gen = detail::generateMeshTangents(mesh, model, maxElements); !gen) {
            return std::unexpected(std::move(gen.error()));
        }
    }
    return mesh;
}
} // namespace

std::expected<fs::path, AssetError>
detail::resolveAssetPath(const fs::path& root, const fs::path& reference) {
    return resolveAssetPath(root, reference, ".gltf");
}
std::expected<fs::path, AssetError> detail::resolveAssetPath(
    const fs::path& root, const fs::path& reference, const fs::path& extension) {
    if (extension == ".hdr" ? !detail::hasHdrExtension(reference)
                            : reference.extension() != extension) {
        return failure(AssetStage::Resolve, reference, "unexpected asset file extension");
    }
    return resolve(root, root, reference);
}
std::expected<StaticMesh, AssetError>
detail::decodeResolvedMesh(const fs::path& root, const fs::path& path, StaticMaterialMode mode) {
    return loadMesh(root, path, mode);
}

StaticAssetCache::StaticAssetCache(std::filesystem::path root, StaticMaterialMode materialMode)
    : m_root(std::move(root)), m_materialMode(materialMode) {}

std::expected<std::shared_ptr<const StaticMesh>, AssetError>
StaticAssetCache::load(const std::filesystem::path& reference) {
    std::error_code error;
    const auto root = fs::canonical(m_root, error);
    if (error || !fs::is_directory(root, error)) {
        return failure(AssetStage::Resolve, m_root, "asset root is not an accessible directory");
    }
    auto path = detail::resolveAssetPath(root, reference);
    if (!path) {
        return std::unexpected(path.error());
    }
    if (const auto cached = m_meshes.find(*path); cached != m_meshes.end()) {
        return cached->second;
    }
    auto loaded = detail::decodeResolvedMesh(root, *path, m_materialMode);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    auto mesh = std::make_shared<const StaticMesh>(std::move(*loaded));
    m_meshes.emplace(std::move(*path), mesh);
    return mesh;
}

} // namespace ar::assets
