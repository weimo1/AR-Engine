#pragma once
#include <cstdint>
#include <expected>
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
namespace ar::render {
struct MipChainConfig {
    std::uint32_t levels = 0;
    bool enabled = true;
};
struct MipChainOutputs {
    RgTexture texture{};
    std::uint32_t levels = 0;
};
// Linear RGBA16F postprocess demonstration. The graph owns all mip views and attachments.
class MipChainPass {
public:
    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& context);
    [[nodiscard]] std::expected<MipChainOutputs, core::Error>
    addToGraph(RenderGraph& graph, RgTexture source, MipChainConfig config = {}) const;

private:
    rhi::PipelineHandle m_pipeline{};
};
} // namespace ar::render
