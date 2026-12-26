#pragma once

#include <cstdint>
#include <optional>

#include "core/Math.h"
#include "render/View.h"
#include "rhi/Types.h"

namespace ar::render {

inline constexpr std::uint32_t kDefaultJitterPeriod = 8u;
inline constexpr std::uint32_t kMaxJitterPeriod = 16u;

// Reference CPU motion evaluation result matching shaders/geometry/gbuffer.glsl (GBUFFER_MOTION).
// Coordinate convention: top-left UV origin, +X right, +Y down.
//   motionUv = previousUnjitteredUv - currentUnjitteredUv
//   historyUv = outputUv + motionUv
// Distinguishes mathematical motion validity (`motionValid`) from screen/frustum history reuse
// eligibility (`historyValid`):
//   encodedValidityFlag() == 1.0  -> motionValid && historyValid (in-screen & in-frustum)
//   encodedValidityFlag() == 0.5  -> motionValid && !historyValid (off-screen / outside clip Z)
//   encodedValidityFlag() == 0.0  -> invalid (no prior transform / behind camera / non-finite)
struct ReferenceMotionSample {
    glm::vec2 motionUv{0.0F, 0.0F};
    float expectedPrevViewDepth = 0.0F;
    bool valid = false;
    bool motionValid = false;
    bool historyValid = false;

    [[nodiscard]] constexpr float encodedValidityFlag() const noexcept {
        if (!motionValid) {
            return 0.0F;
        }
        return historyValid ? 1.0F : 0.5F;
    }
};

// 1-based radical inverse in `base` (base >= 2). Returns 0 for invalid index/base.
[[nodiscard]] float halton(std::uint32_t index, std::uint32_t base) noexcept;

// Centered Halton(2, 3) subpixel jitter offset in input pixels, range [-0.5, +0.5).
// Uses 1-based sequence index `((phaseIndex % clampedPeriod) + 1)` to avoid the (0, 0) degenerate
// first sample while keeping deterministic periodicity.
[[nodiscard]] glm::vec2 halton23JitterPixels(
    std::uint32_t phaseIndex, std::uint32_t period = kDefaultJitterPeriod) noexcept;

// Applies subpixel screen-space displacement `jitterPixels` (+X right, +Y down in top-left UV
// space) to a right-handed Reverse-Z perspective projection paired with negative-height viewport:
//   clipJ.xy = clip.xy + (2*j.x/W, -2*j.y/H) * clip.w
[[nodiscard]] glm::mat4 makeJitteredProjection(
    const glm::mat4& unjitteredProj, rhi::Extent2D extent, glm::vec2 jitterPixels) noexcept;

// Expands an unjittered perspective projection symmetrically by `guardPixels` on all four edges
// so frustum culling conservatively covers maximum subpixel jitter without edge popping.
[[nodiscard]] glm::mat4 makeConservativeCullProjection(
    const glm::mat4& unjitteredProj, rhi::Extent2D extent, float guardPixels = 1.0F) noexcept;

// Produces a complete camera carrying matching jittered proj/viewProj/invViewProj for raster,
// depth reconstruction, lighting, GTAO, skybox, and transparency, alongside unjittered matrices
// and a conservative unjittered culling matrix/frustum.
[[nodiscard]] CameraData applyCameraJitter(
    const CameraData& unjittered,
    rhi::Extent2D extent,
    glm::vec2 jitterPixels,
    float cullGuardPixels = 1.0F) noexcept;

// Converts clip-space coordinates to top-left UV: uv = (0.5 + 0.5*x/w, 0.5 - 0.5*y/w).
// Returns nullopt if w <= 1e-6 or coordinates are non-finite.
[[nodiscard]] std::optional<glm::vec2> projectClipToUv(const glm::vec4& clip) noexcept;

[[nodiscard]] std::optional<glm::vec2>
projectWorldToUv(const glm::mat4& viewProj, const glm::vec3& worldPos) noexcept;

// Exact CPU reference motion calculation for a local-space vertex moving from `prevModel` to
// `curModel` between `prevUnjitteredVP` and `curUnjitteredVP`.
[[nodiscard]] ReferenceMotionSample computeReferenceMotion(
    const glm::mat4& curUnjitteredVP,
    const glm::mat4& prevUnjitteredVP,
    const glm::mat4& prevView,
    const glm::mat4& curModel,
    const glm::mat4& prevModel,
    const glm::vec3& localPos,
    bool hasPreviousTransform) noexcept;

} // namespace ar::render
