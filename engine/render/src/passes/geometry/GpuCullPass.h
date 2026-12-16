#pragma once

#include <cstdint>
#include <expected>

#include "core/Error.h"
#include "render/PassContext.h"
#include "render/RenderGraph.h"
#include "render/RenderGraphTypes.h"
#include "render/RenderPipelineTypes.h"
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
    [[nodiscard]] GpuCullOutputs addToGraph(RenderGraph& graph, const GpuCullInputs& inputs) const;
    void release() noexcept;

private:
    rhi::PipelineHandle m_pipeline{};
};

} // namespace ar::render
