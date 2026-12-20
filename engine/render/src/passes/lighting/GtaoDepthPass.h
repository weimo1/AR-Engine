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
#include "render/graph/RenderGraphTypes.h"

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderGtaoDepthPushParams> {
    using P = gpu::RenderGtaoDepthPushParams;
    static constexpr std::string_view kDefaultLabel = "GtaoDepth";
    static constexpr std::array<ShaderSlotSpec<P>, 2> kSlots = {{
        depthOrColorSlot(&P::sourceSlot, "sourceSlot", rhi::Format::R32Float, true),
        optionalBufferSlot<gpu::FrameGpu>(&P::frameSlot, "frameSlot"),
    }};

    static std::string summarizePush(const P& push) {
        return "level=" + std::to_string(push.level) + " out=" + std::to_string(push.outputWidth) +
               "x" + std::to_string(push.outputHeight) +
               " radius=" + std::to_string(push.radiusMeters);
    }
};

struct GtaoDepthChain {
    Texture viewDepth{};
    std::uint32_t levels = 0u;

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return levels != 0u && viewDepth.valid();
    }
};

// Prefilters Reverse-Z main depth into a positive view-distance R32F mip pyramid (up to 5 levels)
// for wide-radius GTAO marching without dropping odd-edge texels.
class GtaoDepthPass {
public:
    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);

    [[nodiscard]] GtaoDepthChain render(
        RenderContext& ctx, Texture depth, Buffer camera, float radiusMeters, float falloff) const;

    [[nodiscard]] std::expected<GtaoDepthChain, core::Error> addToGraph(
        RenderGraph& graph, RgTexture depth, RgBuffer camera, float radius, float falloff) const;

    void release() noexcept {
        m_depth.reset();
    }

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_depth.valid();
    }

private:
    FullscreenProgram<gpu::RenderGtaoDepthPushParams> m_depth{};
};

} // namespace ar::render
