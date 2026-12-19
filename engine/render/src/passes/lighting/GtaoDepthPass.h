#pragma once
#include "core/Error.h"
#include "render/graph/RenderGraphTypes.h"
#include "rhi/Handles.h"
#include <expected>

namespace ar::render {
class PassPrepareContext;
class RenderGraph;

struct GtaoDepthChain {
    RgTexture texture{};
    std::uint32_t levels{};
};

class GtaoDepthPass {
public:
    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);
    [[nodiscard]] std::expected<GtaoDepthChain, core::Error> addToGraph(
        RenderGraph& graph, RgTexture depth, RgBuffer camera, float radius, float falloff) const;
    void release() noexcept {
        m_pipeline = {};
    }

private:
    rhi::PipelineHandle m_pipeline{};
};
} // namespace ar::render
