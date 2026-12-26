#pragma once

#include <expected>
#include <optional>

#include "core/Error.h"
#include "passes/common/RenderContext.h"
#include "render/graph/RenderGraph.h"
#include "rhi/Types.h"
#include "params/TemporalParams.h"

namespace ar::render {

struct TemporalHistoryExportInputs {
    RgTexture hdrSceneColor{};
    RgTexture mainDepth{};
    RgBuffer cameraFrameBuffer{};
    SharedSamplerSlots samplers{};
    rhi::Extent2D extent{};
    std::optional<RgTexture> writeHdrHistory{};
    std::optional<RgTexture> writeDepthHistory{};
};

struct TemporalHistoryExportOutputs {
    RgTexture historyHdr{};
    RgTexture historyDepth{};
    bool wroteHistoryImages = false;
};

// Owns cross-frame temporal history target export (TA-03), decoupled from GTAO shaders/params.
// Note: TA-03 exports the current un-bloomed linear HDR via a transfer copy and linearizes main
// depth via `render_temporal_history_depth.frag`. Once TA-04 Temporal Resolve lands, resolved HDR
// will write directly into the candidate HDR history target, eliminating the full-screen HDR copy.
class TemporalHistoryExportPass {
public:
    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& context);
    void release() noexcept;

    [[nodiscard]] std::expected<TemporalHistoryExportOutputs, core::Error>
    addToGraph(RenderGraph& graph, const TemporalHistoryExportInputs& inputs) const;

private:
    FullscreenProgram<gpu::RenderTemporalHistoryDepthPushParams> m_depthLinearize{};
};

} // namespace ar::render
