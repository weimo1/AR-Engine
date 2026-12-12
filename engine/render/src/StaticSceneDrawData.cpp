#include "render/StaticSceneDrawData.h"

#include <cstdint>
#include <unordered_map>
#include <utility>

#include "StaticMeshGeometry.h"

namespace ar::render {
namespace {

struct MaterialKey {
    const assets::StaticMesh* mesh = nullptr;
    std::uint32_t materialId = 0u;
    bool hasOverride = false;

    bool operator==(const MaterialKey&) const = default;
};

struct MaterialKeyHash {
    std::size_t operator()(const MaterialKey& key) const noexcept {
        std::size_t h = std::hash<const assets::StaticMesh*>{}(key.mesh);
        h ^= std::hash<std::uint32_t>{}(key.materialId) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
        h ^= std::hash<bool>{}(key.hasOverride) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
        return h;
    }
};

std::expected<AlphaMode, core::Error> toRenderAlphaMode(assets::AlphaMode mode) {
    switch (mode) {
    case assets::AlphaMode::Opaque:
        return AlphaMode::Opaque;
    case assets::AlphaMode::Mask:
        return AlphaMode::Mask;
    case assets::AlphaMode::Blend:
        return AlphaMode::Blend;
    default:
        return detail::invalidStaticGeometry(
            "static mesh material alphaMode must be Opaque, Mask, or Blend");
    }
}

std::expected<StaticDrawMaterial, core::Error>
buildDrawMaterial(const StaticDraw& draw, std::uint32_t fallbackMaterialId) {
    const auto& src = draw.mesh->material;
    StaticDrawMaterial out{};
    out.baseColorFactor =
        draw.materialOverride ? draw.materialOverride->baseColorFactor : src.baseColorFactor;
    out.metallicFactor =
        draw.materialOverride ? draw.materialOverride->metallicFactor : src.metallicFactor;
    out.roughnessFactor =
        draw.materialOverride ? draw.materialOverride->roughnessFactor : src.roughnessFactor;
    out.emissiveFactor =
        draw.materialOverride ? draw.materialOverride->emissiveFactor : src.emissiveFactor;
    out.normalScale = draw.materialOverride ? draw.materialOverride->normalScale : src.normalScale;
    out.occlusionStrength =
        draw.materialOverride ? draw.materialOverride->occlusionStrength : src.occlusionStrength;
    if (draw.materialOverride) {
        out.alphaMode = draw.materialOverride->alphaMode;
        out.alphaCutoff = draw.materialOverride->alphaCutoff;
    } else {
        auto resolvedMode = toRenderAlphaMode(src.alphaMode);
        if (!resolvedMode) {
            return std::unexpected(std::move(resolvedMode.error()));
        }
        out.alphaMode = *resolvedMode;
        out.alphaCutoff = src.alphaCutoff;
    }
    if (out.alphaMode != AlphaMode::Opaque && out.alphaMode != AlphaMode::Mask &&
        out.alphaMode != AlphaMode::Blend) {
        return detail::invalidStaticGeometry(
            "static mesh material alphaMode must be Opaque, Mask, or Blend");
    }
    out.uvScaleOffset =
        draw.materialOverride ? draw.materialOverride->uvScaleOffset : src.uvScaleOffset;
    const bool doubleSided =
        draw.materialOverride ? draw.materialOverride->doubleSided : src.doubleSided;

    if (!detail::isFiniteFloat(out.metallicFactor) || !detail::isFiniteFloat(out.roughnessFactor) ||
        !detail::isFiniteFloat(out.normalScale) || !detail::isFiniteFloat(out.occlusionStrength) ||
        !detail::isFiniteFloat(out.alphaCutoff) || out.alphaCutoff < 0.F ||
        !std::ranges::all_of(out.baseColorFactor, detail::isFiniteFloat) ||
        !std::ranges::all_of(out.emissiveFactor, detail::isFiniteFloat) ||
        !std::ranges::all_of(out.uvScaleOffset, detail::isFiniteFloat)) {
        return detail::invalidStaticGeometry(
            "static mesh has non-finite or out-of-range material factors");
    }

    std::uint32_t flags = 0u;
    if (src.normalTexture.has_value()) {
        flags |= rhi::kMaterialFlagHasNormalMap;
    }
    if (src.emissiveTexture.has_value()) {
        flags |= rhi::kMaterialFlagHasEmissiveMap;
    }
    if (src.occlusionTexture.has_value()) {
        flags |= rhi::kMaterialFlagHasOcclusionMap;
    }
    if (doubleSided) {
        flags |= rhi::kMaterialFlagDoubleSided;
    }
    out.flags = flags;
    out.materialId = draw.materialId != 0u ? draw.materialId : fallbackMaterialId;
    out.source = draw.mesh;
    return out;
}

} // namespace

std::expected<StaticDrawMaterial, core::Error>
detail::buildStaticDrawMaterial(const StaticDraw& draw, std::uint32_t fallbackMaterialId) {
    if (!draw.mesh) {
        return detail::invalidStaticGeometry("material requires a mesh");
    }
    return buildDrawMaterial(draw, fallbackMaterialId);
}

MaterialGpu packMaterialGpu(
    const StaticDrawMaterial& material,
    std::uint32_t baseColorSlot,
    std::uint32_t metalRoughSlot,
    std::uint32_t normalSlot,
    std::uint32_t emissiveSlot,
    std::uint32_t occlusionSlot) noexcept {
    MaterialGpu gpu{};
    gpu.baseColorFactor = material.baseColorFactor;
    gpu.emissiveFactorAndNormalScale = {
        material.emissiveFactor[0],
        material.emissiveFactor[1],
        material.emissiveFactor[2],
        material.normalScale};
    gpu.metallicRoughnessAoCutoff = {
        material.metallicFactor,
        material.roughnessFactor,
        material.occlusionStrength,
        material.alphaCutoff};
    gpu.uvScaleOffset = material.uvScaleOffset;
    gpu.textureSlots0 = {baseColorSlot, metalRoughSlot, normalSlot, emissiveSlot};
    gpu.textureSlots1 = {occlusionSlot, 0u, 0u, 0u};
    gpu.flags = material.flags;
    gpu.alphaMode = static_cast<std::uint32_t>(material.alphaMode);
    gpu.materialId = material.materialId;
    gpu.flagsReserved = 0u;
    gpu.reserved = {0u, 0u, 0u, 0u};
    return gpu;
}

std::expected<StaticSceneDrawData, core::Error>
packStaticSceneDrawData(const StaticRenderInput& input, StaticDrawLimits limits) {
    if (input.draws.size() > limits.instances) {
        return detail::invalidStaticGeometry("static scene exceeds packed instance capacity");
    }
    StaticSceneDrawData data;
    data.instances.reserve(input.draws.size());
    std::unordered_map<const assets::StaticMesh*, std::uint32_t> meshIndices;
    std::unordered_map<MaterialKey, std::uint32_t, MaterialKeyHash> materialIndices;
    for (const auto& draw : input.draws) {
        if (!draw.mesh) {
            return detail::invalidStaticGeometry("static draw is missing a mesh");
        }
        auto normalMatrix = detail::computeStaticNormalMatrix(draw.modelMatrix);
        if (!normalMatrix) {
            return std::unexpected(std::move(normalMatrix.error()));
        }
        const auto [meshEntry, meshInserted] = meshIndices.try_emplace(
            draw.mesh.get(), static_cast<std::uint32_t>(data.meshes.size()));
        if (meshInserted) {
            auto range = detail::appendStaticMeshGeometry(
                data.vertices, data.indices, *draw.mesh, limits, true);
            if (!range) {
                return std::unexpected(std::move(range.error()));
            }
            data.meshes.push_back(*range);
        }
        const std::uint32_t meshIdx = meshEntry->second;

        std::uint32_t matIdx = 0u;
        const bool deduplicateMat = !draw.materialOverride.has_value() || draw.materialId != 0u;
        if (deduplicateMat) {
            const MaterialKey key{
                draw.mesh.get(), draw.materialId, draw.materialOverride.has_value()};
            if (const auto existing = materialIndices.find(key);
                existing != materialIndices.end()) {
                matIdx = existing->second;
            } else {
                auto built =
                    buildDrawMaterial(draw, static_cast<std::uint32_t>(data.materials.size() + 1u));
                if (!built) {
                    return std::unexpected(std::move(built.error()));
                }
                matIdx = static_cast<std::uint32_t>(data.materials.size());
                data.materials.push_back(std::move(*built));
                materialIndices.emplace(key, matIdx);
            }
        } else {
            auto built =
                buildDrawMaterial(draw, static_cast<std::uint32_t>(data.materials.size() + 1u));
            if (!built) {
                return std::unexpected(std::move(built.error()));
            }
            matIdx = static_cast<std::uint32_t>(data.materials.size());
            data.materials.push_back(std::move(*built));
        }

        data.instances.push_back(
            {draw.objectId, meshIdx, matIdx, draw.modelMatrix, *normalMatrix, draw.castShadows});
    }
    return data;
}

} // namespace ar::render
