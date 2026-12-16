#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <vector>

#include <cstddef>

#include "core/Error.h"
#include "render/scene/StaticRenderInput.h"
#include "render/scene/StaticSceneDraw.h"

namespace ar::render {

struct PackedStaticVertex {
    std::array<float, 3> position{};
    std::array<float, 2> uv{};
    std::array<float, 3> normal{};
    std::array<float, 4> tangent{1.F, 0.F, 0.F, 1.F};
};
static_assert(sizeof(PackedStaticVertex) == 48u);
static_assert(offsetof(PackedStaticVertex, position) == 0u);
static_assert(offsetof(PackedStaticVertex, uv) == 12u);
static_assert(offsetof(PackedStaticVertex, normal) == 20u);
static_assert(offsetof(PackedStaticVertex, tangent) == 32u);

// Exact 128B (8 x 16B) GPU material SSBO layout shared 1:1 with
// shaders/common/static_scene_types.glsl.
struct alignas(16) MaterialGpu {
    std::array<float, 4> baseColorFactor{1.F, 1.F, 1.F, 1.F};
    std::array<float, 4> emissiveFactorAndNormalScale{0.F, 0.F, 0.F, 1.F};
    std::array<float, 4> metallicRoughnessAoCutoff{1.F, 1.F, 1.F, 0.5F};
    std::array<float, 4> uvScaleOffset{1.F, 1.F, 0.F, 0.F};
    std::array<std::uint32_t, 4> textureSlots0{
        0u, 0u, 0u, 0u}; // baseColor, metalRough, normal, emissive
    std::array<std::uint32_t, 4> textureSlots1{0u, 0u, 0u, 0u}; // occlusion, 0, 0, 0
    std::uint32_t flags = 0u;
    std::uint32_t alphaMode = 0u;
    std::uint32_t materialId = 0u;
    std::uint32_t flagsReserved = 0u;
    std::array<std::uint32_t, 4> reserved{0u, 0u, 0u, 0u};
};
static_assert(sizeof(MaterialGpu) == 128u);
static_assert(offsetof(MaterialGpu, baseColorFactor) == 0u);
static_assert(offsetof(MaterialGpu, emissiveFactorAndNormalScale) == 16u);
static_assert(offsetof(MaterialGpu, metallicRoughnessAoCutoff) == 32u);
static_assert(offsetof(MaterialGpu, uvScaleOffset) == 48u);
static_assert(offsetof(MaterialGpu, textureSlots0) == 64u);
static_assert(offsetof(MaterialGpu, textureSlots1) == 80u);
static_assert(offsetof(MaterialGpu, flags) == 96u);
static_assert(offsetof(MaterialGpu, reserved) == 112u);

struct StaticMeshRange {
    std::uint32_t firstIndex;
    std::uint32_t indexCount;
    std::int32_t vertexOffset;
    std::array<float, 3> minimum;
    std::array<float, 3> maximum;
};

struct StaticDrawInstance {
    std::uint64_t objectId;
    std::uint32_t meshIndex;
    std::uint32_t materialIndex;
    std::array<float, 16> modelMatrix;
    std::array<float, 12> normalMatrix;
    bool castShadows = true;
};

struct StaticDrawMaterial {
    std::array<float, 4> baseColorFactor{1.F, 1.F, 1.F, 1.F};
    float metallicFactor = 1.F;
    float roughnessFactor = 1.F;
    std::array<float, 3> emissiveFactor{0.F, 0.F, 0.F};
    float normalScale = 1.F;
    float occlusionStrength = 1.F;
    AlphaMode alphaMode = AlphaMode::Opaque;
    float alphaCutoff = 0.5F;
    std::array<float, 4> uvScaleOffset{1.F, 1.F, 0.F, 0.F};
    std::uint32_t flags = 0u;
    std::uint32_t materialId = 0u;
    // Retains source images until the binding path has uploaded them.
    std::shared_ptr<const assets::StaticMesh> source;
};

struct StaticSceneDrawData {
    std::vector<PackedStaticVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<StaticMeshRange> meshes;
    std::vector<StaticDrawInstance> instances;
    std::vector<StaticDrawMaterial> materials;
};

struct StaticDrawLimits {
    std::uint32_t vertices = 0x7fffffff;
    std::uint32_t indices = 0xffffffff;
    std::uint32_t instances = 0xffffffff;
};

[[nodiscard]] MaterialGpu packMaterialGpu(
    const StaticDrawMaterial& material,
    std::uint32_t baseColorSlot,
    std::uint32_t metalRoughSlot,
    std::uint32_t normalSlot = 0u,
    std::uint32_t emissiveSlot = 0u,
    std::uint32_t occlusionSlot = 0u) noexcept;

std::expected<StaticSceneDrawData, core::Error>
packStaticSceneDrawData(const StaticRenderInput& input, StaticDrawLimits limits = {});

} // namespace ar::render
