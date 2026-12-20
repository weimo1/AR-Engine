#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "params/OutputParams.h"
#include "passes/common/RenderContext.h"

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderMipPushParams> {
    using P = gpu::RenderMipPushParams;
    static constexpr std::string_view kDefaultLabel = "MipChain";
    static constexpr std::array<ShaderSlotSpec<P>, 1> kSlots = {{
        colorSlot(&P::sourceSlot, "sourceSlot", rhi::Format::Rgba16Float, false),
    }};

    static std::string summarizePush(const P& push) {
        return "dst=" + std::to_string(push.destinationWidth) + "x" +
               std::to_string(push.destinationHeight);
    }
};

struct MipChainConfig {
    std::uint32_t levels = 0u;
    bool enabled = true;
};

struct MipChainOutputs {
    RgTexture texture{};
    std::uint32_t levels = 0u;
};

// Linear RGBA16F postprocess mip-chain reduction. The graph owns all mip views and attachments.
class MipChainPass {
public:
    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& context);

    [[nodiscard]] MipChainOutputs
    render(RenderContext& ctx, Texture source, MipChainConfig config = {}) const;

    [[nodiscard]] std::expected<MipChainOutputs, core::Error>
    addToGraph(RenderGraph& graph, RgTexture source, MipChainConfig config = {}) const;

private:
    FullscreenProgram<gpu::RenderMipPushParams> m_reduce{};
};

} // namespace ar::render
