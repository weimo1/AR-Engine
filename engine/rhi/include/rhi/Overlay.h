#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace ar::rhi {

// Logical handle for a texture sampled by OverlayDraw. Index identifies the logical registry slot
// (0 = font atlas, 1 = active offscreen scene viewport, 2..63 = user textures); generation
// invalidates stale references after texture unregistration or viewport recreation.
struct OverlayTextureId {
    std::uint32_t index = 0u;
    std::uint32_t generation = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return generation != 0u;
    }

    constexpr bool operator==(const OverlayTextureId&) const noexcept = default;
};

inline constexpr std::uint32_t kOverlayTextureCapacity = 64u;
inline constexpr std::uint32_t kOverlayFontTextureIndex = 0u;
inline constexpr std::uint32_t kOverlayViewportTextureIndex = 1u;
inline constexpr std::uint32_t kOverlayUserTextureBaseIndex = 2u;
inline constexpr std::uint32_t kOverlayUserTextureCapacity =
    kOverlayTextureCapacity - kOverlayUserTextureBaseIndex;
inline constexpr OverlayTextureId kFontOverlayTextureId{kOverlayFontTextureIndex, 1u};

[[nodiscard]] constexpr std::uint64_t packOverlayTextureId(OverlayTextureId id) noexcept {
    return (static_cast<std::uint64_t>(id.generation) << 32u) |
           static_cast<std::uint64_t>(id.index);
}

[[nodiscard]] constexpr OverlayTextureId unpackOverlayTextureId(std::uint64_t packed) noexcept {
    return OverlayTextureId{
        static_cast<std::uint32_t>(packed & 0xffffffffu),
        static_cast<std::uint32_t>(packed >> 32u)};
}

enum class SceneOutputMode : std::uint8_t {
    Direct = 0u,
    EditorViewport = 1u,
};

struct ViewportRequest {
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;

    constexpr bool operator==(const ViewportRequest&) const noexcept = default;
};

struct ViewportSnapshot {
    OverlayTextureId texture{};
    std::uint64_t generation = 0u;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    bool available = false;

    constexpr bool operator==(const ViewportSnapshot&) const noexcept = default;
};

// Logical panel content rectangle in window UI coordinates (origin top-left).
struct ViewportRect {
    float x = 0.F;
    float y = 0.F;
    float width = 0.F;
    float height = 0.F;
};

// Maps a panel content rect in logical window coordinates to a clamped pixel render extent.
// Collapsed or non-finite rects return {0, 0} without failing so callers can pause viewport draws.
[[nodiscard]] inline ViewportRequest computeViewportRenderExtent(
    const ViewportRect& panelRect,
    float framebufferScaleX,
    float framebufferScaleY,
    std::uint32_t maxExtent = 8192u) noexcept {
    if (!std::isfinite(panelRect.width) || !std::isfinite(panelRect.height) ||
        !std::isfinite(framebufferScaleX) || !std::isfinite(framebufferScaleY) ||
        panelRect.width <= 0.F || panelRect.height <= 0.F || framebufferScaleX <= 0.F ||
        framebufferScaleY <= 0.F || maxExtent == 0u) {
        return ViewportRequest{0u, 0u};
    }
    const double rawW = std::floor(static_cast<double>(panelRect.width) * framebufferScaleX + 0.5);
    const double rawH = std::floor(static_cast<double>(panelRect.height) * framebufferScaleY + 0.5);
    if (!std::isfinite(rawW) || !std::isfinite(rawH) || rawW < 1.0 || rawH < 1.0) {
        return ViewportRequest{0u, 0u};
    }
    const auto clampedW =
        static_cast<std::uint32_t>(std::clamp<double>(rawW, 1.0, static_cast<double>(maxExtent)));
    const auto clampedH =
        static_cast<std::uint32_t>(std::clamp<double>(rawH, 1.0, static_cast<double>(maxExtent)));
    return ViewportRequest{clampedW, clampedH};
}

// Maps a logical window cursor position into offscreen viewport render pixel coordinates.
// Returns std::nullopt when the cursor is outside panelRect or the viewport has zero size.
[[nodiscard]] inline std::optional<std::array<float, 2>> mapPanelPointToViewportPixel(
    float screenX,
    float screenY,
    const ViewportRect& panelRect,
    const ViewportRequest& renderExtent) noexcept {
    if (!std::isfinite(screenX) || !std::isfinite(screenY) || !std::isfinite(panelRect.x) ||
        !std::isfinite(panelRect.y) || !std::isfinite(panelRect.width) ||
        !std::isfinite(panelRect.height) || panelRect.width <= 0.F || panelRect.height <= 0.F ||
        renderExtent.width == 0u || renderExtent.height == 0u) {
        return std::nullopt;
    }
    const float localX = screenX - panelRect.x;
    const float localY = screenY - panelRect.y;
    if (localX < 0.F || localY < 0.F || localX >= panelRect.width || localY >= panelRect.height) {
        return std::nullopt;
    }
    const float u = localX / panelRect.width;
    const float v = localY / panelRect.height;
    return std::array<float, 2>{
        u * static_cast<float>(renderExtent.width), v * static_cast<float>(renderExtent.height)};
}

// Matches Dear ImGui's default 20-byte ImDrawVert layout (pos, uv, packed ABGR8 color).
struct OverlayVertex {
    float x = 0.F;
    float y = 0.F;
    float u = 0.F;
    float v = 0.F;
    std::uint32_t rgba8 = 0u;
};

static_assert(sizeof(OverlayVertex) == 20u);

struct OverlayDrawCommand {
    std::uint32_t indexOffset = 0u;
    std::uint32_t indexCount = 0u;
    std::int32_t vertexOffset = 0;
    std::int32_t clipX = 0;
    std::int32_t clipY = 0;
    std::uint32_t clipWidth = 0u;
    std::uint32_t clipHeight = 0u;
    OverlayTextureId texture = kFontOverlayTextureId;
};

struct OverlayDrawList {
    float displayWidth = 0.F;
    float displayHeight = 0.F;
    std::vector<OverlayVertex> vertices;
    std::vector<std::uint16_t> indices;
    std::vector<OverlayDrawCommand> commands;
};

struct OverlayFontAtlas {
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::vector<std::uint8_t> rgba;
};

struct OverlayTextureDesc {
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::vector<std::uint8_t> rgba;
    // When true (default for UI icons/color textures), texels are treated as sRGB-encoded RGBA8.
    bool srgb = true;
};

struct OverlayShaders {
    std::vector<std::uint32_t> vertex;
    std::vector<std::uint32_t> fragment;
};

} // namespace ar::rhi
