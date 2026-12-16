#pragma once

#include <expected>
#include <string_view>

#include "core/Error.h"
#include "render/graph/PassContext.h"
#include "rhi/Handles.h"
#include "rhi/Pipeline.h"
#include "rhi/Types.h"

namespace ar::render {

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

} // namespace ar::render
