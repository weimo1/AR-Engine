#pragma once

#include <cstdint>
#include <expected>

#include "core/Error.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/frame/RenderPipelineTypes.h"
#include "rhi/Handles.h"

namespace ar::render {

struct GpuCullInputs {
    RgBuffer instances{};
    RgBuffer frame{};
    std::uint32_t instanceCount = 0u;
    std::uint32_t capacity = 0u;
};

class GpuCullPass {
public:
    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);
    [[nodiscard]] std::expected<GpuCullOutputs, core::Error>
    addToGraph(RenderGraph& graph, const GpuCullInputs& inputs) const;
    void release() noexcept;

private:
    rhi::PipelineHandle m_pipeline{};
};

} // namespace ar::render
