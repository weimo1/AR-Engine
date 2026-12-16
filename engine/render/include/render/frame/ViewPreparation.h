#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

#include "LightGpu.h"
#include "core/Error.h"
#include "render/scene/StaticRenderInput.h"
#include "render/scene/StaticSceneDraw.h"
#include "render/View.h"
#include "rhi/Image.h"

namespace ar::render {

// Packed GPU LightGpu payload (matches shaders/shared/LightGpu.h, 128 bytes, 16-byte aligned).
struct alignas(16) PackedLightGpu {
    std::array<std::byte, 128> bytes{};
};

// Pure stateless view & lighting preparation utilities (zero GPU ownership).
[[nodiscard]] std::expected<CameraData, core::Error>
buildCameraData(const StaticCamera& camera, rhi::Extent2D extent);

[[nodiscard]] PackedLightGpu packLightGpu(
    const DirectionalLightingState& lighting,
    const CameraData& camera,
    float skyIntensity,
    std::uint32_t envSpecularMipCount) noexcept;

// Validates and packs bounded Point/Spot lights (glTF KHR_lights_punctual, max 64, 64B each).
[[nodiscard]] std::expected<std::vector<gpu::LocalLightGpu>, core::Error>
packLocalLights(std::span<const LocalLight> lights);

} // namespace ar::render
