#pragma once

#include "render/graph/PassContext.h"
#include "rhi/Types.h"

namespace ar::render {

// Negative-height viewport matching the main view's unflipped projection, preserving renderArea
// offset so sub-rect viewports stay aligned.
[[nodiscard]] constexpr rhi::Viewport makeFlippedYViewport(rhi::Rect2D area) noexcept {
    return rhi::Viewport{
        static_cast<float>(area.offset.x),
        static_cast<float>(area.offset.y) + static_cast<float>(area.extent.height),
        static_cast<float>(area.extent.width),
        -static_cast<float>(area.extent.height),
        0.F,
        1.F};
}

// Positive-height viewport matching standard-Z projections (e.g. directional shadow map),
// preserving renderArea offset.
[[nodiscard]] constexpr rhi::Viewport makePositiveYViewport(rhi::Rect2D area) noexcept {
    return rhi::Viewport{
        static_cast<float>(area.offset.x),
        static_cast<float>(area.offset.y),
        static_cast<float>(area.extent.width),
        static_cast<float>(area.extent.height),
        0.F,
        1.F};
}

inline void setFlippedYViewport(RasterContext& ctx) {
    ctx.setViewport(makeFlippedYViewport(ctx.renderArea()));
}

inline void setPositiveYViewport(RasterContext& ctx) {
    ctx.setViewport(makePositiveYViewport(ctx.renderArea()));
}

} // namespace ar::render
