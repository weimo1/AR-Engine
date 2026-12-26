#pragma once

#include <cstdint>
#include <expected>
#include <optional>

#include "core/Error.h"
#include "params/TemporalParams.h"
#include "passes/common/ComputeDispatch.h"
#include "passes/common/RenderContext.h"
#include "render/View.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/SharedSamplerSlots.h"

namespace ar::render {

struct TaaInputs {
    RgTexture currentHdr{};
    RgTexture currentDepth{};
    RgTexture motion{};
    RgBuffer frame{};
    RgBuffer temporalView{};
    SharedSamplerSlots samplers{};
    std::optional<RgTexture> prevHdrHistory{};
    std::optional<RgTexture> prevDepthHistory{};
    std::optional<RgTexture> writeHdrHistory{};
    std::optional<RgTexture> writeDepthHistory{};
    std::optional<RgTexture> reactiveMask{};
    bool reactiveIsRevealage = false;
    std::uint32_t historyAge = 0u;
    rhi::Extent2D extent{};
};

struct TaaOutputs {
    RgTexture resolvedHdr{};
    RgTexture refDepth{};
    RgTexture debugVis{};
    bool wroteHistoryImages = false;
};

[[nodiscard]] TaaSupport
evaluateTaaSupport(const rhi::DeviceCaps& caps, const MotionVectorSupport& motionSupport);

// Native Resolution Temporal Anti-Aliasing Resolve (TA-04..TA-08):
// 8x8 Compute Shader writing unsharpened fixed-grid resolved linear HDR directly into
// `writeHdrHistory` (eliminating extra full-screen HDR copies) alongside fixed-grid reference
// view depth `writeDepthHistory`. Optional diagnostic views render to a separate transient image
// without polluting cross-frame history.
class TaaPass {
public:
    TaaPass() = default;
    ~TaaPass() = default;
    TaaPass(const TaaPass&) = delete;
    TaaPass& operator=(const TaaPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error>
    prepare(PassPrepareContext& ctx, const MotionVectorSupport& motionSupport);
    void release() noexcept;

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_prepared;
    }
    [[nodiscard]] const TaaSupport& support() const noexcept {
        return m_support;
    }

    [[nodiscard]] std::expected<TaaOutputs, core::Error>
    addToGraph(RenderGraph& graph, const TaaInputs& inputs, const TaaSettings& settings) const;

private:
    ComputeProgram<gpu::RenderTaaResolvePushParams> m_resolve{};
    TaaSupport m_support{};
    bool m_prepared = false;
};

} // namespace ar::render
