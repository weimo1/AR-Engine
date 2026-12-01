#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>

#include "core/Error.h"
#include "render/StaticRenderInput.h"
#include "render/View.h"
#include "rhi/Image.h"
#include "rhi/StaticSceneDraw.h"

namespace ar::render {

// Packed GPU LightGpu payload (matches shaders/shared/LightGpu.h, 128 bytes, 16-byte aligned).
struct alignas(16) PackedLightGpu {
    std::array<std::byte, 128> bytes{};
};

// Pure stateless view & lighting preparation utilities (zero GPU ownership).
[[nodiscard]] std::expected<CameraData, core::Error>
buildCameraData(const StaticCamera& camera, rhi::Extent2D extent);

[[nodiscard]] PackedLightGpu packLightGpu(
    const rhi::DirectionalLightingState& lighting,
    const CameraData& camera,
    float skyIntensity,
    std::uint32_t envSpecularMipCount) noexcept;

} // namespace ar::render
