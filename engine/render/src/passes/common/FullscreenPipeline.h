#pragma once

#include <array>
#include <expected>
#include <optional>
#include <string_view>

#include "core/Error.h"
#include "render/graph/PassContext.h"
#include "rhi/Handles.h"
#include "rhi/Pipeline.h"
#include "rhi/Types.h"

namespace ar::render {

// Common fullscreen blend presets shared by additive filters and premultiplied overlays.
inline constexpr rhi::BlendState kPremultipliedAlphaBlend{
    true,
    rhi::BlendFactor::One,
    rhi::BlendFactor::OneMinusSrcAlpha,
    rhi::BlendOp::Add,
    rhi::BlendFactor::One,
    rhi::BlendFactor::OneMinusSrcAlpha,
    rhi::BlendOp::Add,
    0xFu};

inline constexpr rhi::BlendState kAdditiveBlend{
    true,
    rhi::BlendFactor::One,
    rhi::BlendFactor::One,
    rhi::BlendOp::Add,
    rhi::BlendFactor::One,
    rhi::BlendFactor::One,
    rhi::BlendOp::Add,
    0xFu};

// Standard single-target fullscreen triangle PSO specification (loads "fullscreen.vert",
// CullMode::None, depth test/write disabled).
struct FullscreenPipelineDesc {
    std::string_view fragmentShader{};
    rhi::Format colorFormat = rhi::Format::Undefined;
    rhi::BlendState blend{};
    std::string_view debugName{};
};

[[nodiscard]] std::expected<rhi::PipelineHandle, core::Error>
prepareFullscreenPipeline(PassPrepareContext& ctx, const FullscreenPipelineDesc& desc);

// The cache owns pipelines. Publish handles together only after every stage succeeds.
struct FullscreenStage {
    rhi::PipelineHandle& output;
    FullscreenPipelineDesc desc;
    std::optional<core::Error> setupError{};
};

template <std::size_t N>
[[nodiscard]] std::expected<void, core::Error>
prepareFullscreenStages(PassPrepareContext& ctx, const FullscreenStage (&stages)[N]) {
    std::array<rhi::PipelineHandle, N> handles{};
    for (std::size_t i = 0; i < N; ++i) {
        if (stages[i].setupError.has_value()) {
            return std::unexpected(*stages[i].setupError);
        }
        auto handle = prepareFullscreenPipeline(ctx, stages[i].desc);
        if (!handle) {
            return std::unexpected(handle.error());
        }
        handles[i] = *handle;
    }
    for (std::size_t i = 0; i < N; ++i) {
        stages[i].output = handles[i];
    }
    return {};
}

} // namespace ar::render
