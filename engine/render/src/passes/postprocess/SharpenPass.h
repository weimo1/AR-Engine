#pragma once

#include <cstdint>
#include <expected>

#include "core/Error.h"
#include "params/PostProcessParams.h"
#include "passes/common/ComputeDispatch.h"
#include "passes/common/RenderContext.h"
#include "render/View.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"

namespace ar::render {

struct SharpenInputs {
    RgTexture sourceHdr{};
    rhi::Extent2D extent{};
};

struct SharpenOutputs {
    RgTexture sharpenedHdr{};
    RgTexture debugVis{};
};

[[nodiscard]] SharpenSupport evaluateSharpenSupport(const rhi::DeviceCaps& caps);

// Optional Display-Branch Adaptive Sharpening pass (TA-09):
// Runs in perceptually compressed linear HDR c / (1 + c) AFTER TaaPass and BEFORE ShaderLab /
// Bloom / Display. Always writes to a separate transient RGBA16F texture so sharpened results
// NEVER feed back into TAA NextHistoryHdr.
class SharpenPass {
public:
    SharpenPass() = default;
    ~SharpenPass() = default;
    SharpenPass(const SharpenPass&) = delete;
    SharpenPass& operator=(const SharpenPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);
    void release() noexcept;

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_prepared;
    }
    [[nodiscard]] const SharpenSupport& support() const noexcept {
        return m_support;
    }

    [[nodiscard]] std::expected<SharpenOutputs, core::Error> addToGraph(
        RenderGraph& graph, const SharpenInputs& inputs, const SharpenSettings& settings) const;

private:
    ComputeProgram<gpu::RenderSharpenPushParams> m_sharpen{};
    SharpenSupport m_support{};
    bool m_prepared = false;
};

} // namespace ar::render
