#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "FrameGpu.h"
#include "core/Error.h"
#include "params/GtaoParams.h"
#include "passes/common/RenderContext.h"
#include "passes/lighting/GtaoDepthPass.h"
#include "render/View.h"
#include "render/graph/RenderGraphTypes.h"

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderGtaoPushParams> {
    using P = gpu::RenderGtaoPushParams;
    static constexpr std::string_view kDefaultLabel = "GtaoMain";
    static constexpr std::array<float, 4> kDefaultDebugColor{0.35F, 0.75F, 0.55F, 1.0F};
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{8u, 8u, 1u};
    static constexpr std::array<ShaderSlotSpec<P>, 5> kSlots = {{
        depthSlot(&P::depthSlot, "depthSlot"),
        colorSlot(&P::normalSlot, "normalSlot", rhi::Format::Rgba16Float),
        bufferSlot<gpu::FrameGpu>(&P::frameSlot, "frameSlot"),
        optionalColorSlot(&P::mipDepthSlot, "mipDepthSlot", rhi::Format::R32Float, true),
        optionalWriteStorageTextureSlot(&P::outAoSlot, "outAoSlot", rhi::Format::R8Unorm),
    }};

    static std::string summarizePush(const P& push) {
        return "out=" + std::to_string(push.outputWidth) + "x" + std::to_string(push.outputHeight) +
               " radius=" + std::to_string(push.radiusMeters) +
               " strength=" + std::to_string(push.strength) +
               " slices=" + std::to_string(push.sliceCount) +
               " steps=" + std::to_string(push.stepsPerSide) +
               " maxMip=" + std::to_string(push.maxDepthMip) +
               " smoothLod=" + std::to_string(push.smoothDepthLod) +
               " maxRadPx=" + std::to_string(push.maxScreenRadiusPx) +
               " thickMode=" + std::to_string(push.thicknessMode) +
               " thick=" + std::to_string(push.thicknessHeuristic);
    }
};

template <> struct ShaderPushContract<gpu::RenderGtaoBlurPushParams> {
    using P = gpu::RenderGtaoBlurPushParams;
    static constexpr std::string_view kDefaultLabel = "GtaoBlur";
    static constexpr std::array<float, 4> kDefaultDebugColor{0.45F, 0.85F, 0.65F, 1.0F};
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{8u, 8u, 1u};
    static constexpr std::array<ShaderSlotSpec<P>, 5> kSlots = {{
        colorSlot(&P::rawAoSlot, "rawAoSlot", rhi::Format::R8Unorm),
        depthSlot(&P::depthSlot, "depthSlot"),
        colorSlot(&P::normalSlot, "normalSlot", rhi::Format::Rgba16Float),
        bufferSlot<gpu::FrameGpu>(&P::frameSlot, "frameSlot"),
        optionalWriteStorageTextureSlot(&P::outAoSlot, "outAoSlot", rhi::Format::R8Unorm),
    }};

    static std::string summarizePush(const P& push) {
        return "out=" + std::to_string(push.outputWidth) + "x" + std::to_string(push.outputHeight);
    }
};

struct GtaoInput {
    SurfaceInput surface{};
    GtaoSettings settings{};
    std::uint64_t bindingEpoch = 0u;
};

// Autonomous Ground Truth Ambient Occlusion pass (E1c):
//   Optional prepass : GtaoDepthPass (R32Float view-distance mip pyramid)
//   Stage 1 (GtaoMain): spatial horizon-based GTAO in view space (R8Unorm, render_gtao[_mips].frag)
//   Stage 2 (GtaoBlur): 5x5 depth/normal-aware bilateral filter (R8Unorm, render_gtao_blur.frag)
// Returns the filtered AO texture (zero passes and zero transient textures when disabled).
class GtaoPass {
public:
    GtaoPass() = default;
    ~GtaoPass() = default;

    GtaoPass(const GtaoPass&) = delete;
    GtaoPass& operator=(const GtaoPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);

    [[nodiscard]] Texture render(RenderContext& ctx, const GtaoInput& in) const;

    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph& graph, const GtaoInput& input) const;

    void release() noexcept;

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_depth.isPrepared() && m_evaluate.valid() && m_evaluateMips.valid() &&
               m_bilateral.valid();
    }

    [[nodiscard]] const GtaoDepthComputeSupport& depthComputeSupport() const noexcept {
        return m_depth.computeSupport();
    }

    [[nodiscard]] const GtaoComputeSupport& aoComputeSupport() const noexcept {
        return m_aoComputeSupport;
    }

private:
    GtaoDepthPass m_depth{};
    FullscreenProgram<gpu::RenderGtaoPushParams> m_evaluate{};
    FullscreenProgram<gpu::RenderGtaoPushParams> m_evaluateMips{};
    ComputeProgram<gpu::RenderGtaoPushParams> m_computeEvaluate{};
    ComputeProgram<gpu::RenderGtaoPushParams> m_computeEvaluateMips{};
    FullscreenProgram<gpu::RenderGtaoBlurPushParams> m_bilateral{};
    ComputeProgram<gpu::RenderGtaoBlurPushParams> m_computeBlurDirect{};
    ComputeProgram<gpu::RenderGtaoBlurPushParams> m_computeBlurShared8{};
    ComputeProgram<gpu::RenderGtaoBlurPushParams> m_computeBlurShared16{};
    GtaoComputeSupport m_aoComputeSupport{};
    std::uint64_t m_bindingEpoch = 0u;
};

} // namespace ar::render
