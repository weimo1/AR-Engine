#pragma once

#include <cstdint>
#include <span>

#include "render/graph/RenderGraphTypes.h"

namespace ar::render {

inline constexpr std::uint32_t kMaxOverlayPassTextures = 64u;

// Engine-agnostic 20-byte UI vertex matching Dear ImGui's default ImDrawVert binary layout
// (zero ImGui header dependency in ar_render).
struct OverlayVertex {
    float x = 0.0F;
    float y = 0.0F;
    float u = 0.0F;
    float v = 0.0F;
    std::uint32_t rgba8 = 0u;
};
static_assert(sizeof(OverlayVertex) == 20u, "OverlayVertex must match 20-byte packed UI layout");

// Declares one RenderGraph texture available to OverlayPass draw commands in this frame.
struct OverlayTextureBinding {
    RgTexture texture{};
    bool decodeTexelSrgb = false;
};

struct OverlayPassDrawCommand {
    std::uint32_t indexOffset = 0u;
    std::uint32_t indexCount = 0u;
    std::int32_t vertexOffset = 0;
    std::int32_t clipX = 0;
    std::int32_t clipY = 0;
    std::uint32_t clipWidth = 0u;
    std::uint32_t clipHeight = 0u;
    std::uint32_t textureIndex = 0u;
};

// Non-owning UI draw list snapshot passed to OverlayPass::addToGraph().
struct OverlayDrawData {
    float displayWidth = 0.0F;
    float displayHeight = 0.0F;
    std::span<const OverlayVertex> vertices;
    std::span<const std::uint16_t> indices;
    std::span<const OverlayPassDrawCommand> commands;
};

template <> struct IsFrameCopyable<OverlayPassDrawCommand> : std::true_type {};

} // namespace ar::render
