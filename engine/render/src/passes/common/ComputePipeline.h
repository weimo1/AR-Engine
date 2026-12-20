#pragma once

#include <array>
#include <expected>
#include <optional>
#include <string_view>

#include "core/Error.h"
#include "render/graph/PassContext.h"
#include "rhi/Handles.h"
#include "rhi/Pipeline.h"

namespace ar::render {

struct ComputePipelineDesc {
    std::string_view computeShader{};
    std::string_view debugName{};
};

[[nodiscard]] inline std::expected<rhi::PipelineHandle, core::Error>
prepareComputePipeline(PassPrepareContext& ctx, const ComputePipelineDesc& desc) {
    auto shader = ctx.shaders().getOrLoad(desc.computeShader);
    if (!shader) {
        return std::unexpected(shader.error());
    }
    rhi::ComputePipelineDesc rhiDesc{};
    rhiDesc.computeShader = *shader;
    rhiDesc.debugName = desc.debugName.empty() ? desc.computeShader : desc.debugName;
    return ctx.pipelines().getOrCreateComputePipeline(rhiDesc);
}

struct ComputeStage {
    rhi::PipelineHandle& output;
    ComputePipelineDesc desc;
    std::optional<core::Error> setupError{};
};

template <std::size_t N>
[[nodiscard]] std::expected<void, core::Error>
prepareComputeStages(PassPrepareContext& ctx, const ComputeStage (&stages)[N]) {
    std::array<rhi::PipelineHandle, N> handles{};
    for (std::size_t i = 0; i < N; ++i) {
        if (stages[i].setupError.has_value()) {
            return std::unexpected(*stages[i].setupError);
        }
        auto handle = prepareComputePipeline(ctx, stages[i].desc);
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
