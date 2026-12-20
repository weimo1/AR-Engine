#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "core/Error.h"
#include "params/PostProcessParams.h"
#include "passes/common/RenderContext.h"
#include "render/View.h"

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderBloomPushParams> {
    using P = gpu::RenderBloomPushParams;
    static constexpr std::string_view kDefaultLabel = "BloomDown";
    static constexpr std::array<ShaderSlotSpec<P>, 2> kSlots = {{
        colorSlot(&P::sourceSlot, "sourceSlot", rhi::Format::Rgba16Float, false),
        samplerSlot(&P::samplerSlot, "samplerSlot"),
    }};

    static std::string summarizePush(const P& push) {
        return "dst=" + std::to_string(push.dstWidth) + "x" + std::to_string(push.dstHeight) +
               " threshold=" + std::to_string(push.threshold) +
               " radius=" + std::to_string(push.filterRadius);
    }
};

struct BloomInputs {
    RgTexture hdr{};
    std::uint64_t bindingEpoch = 0u;
};

struct BloomPassOutputs {
    RgTexture bloom{};
    std::uint32_t mipLevels = 0u;
};

struct BloomInput {
    Texture sceneHdr{};
    BloomSettings settings{};
};

struct BloomOutput {
    Texture pyramid{};
    std::uint32_t levels = 0u;
};

// Autonomous HDR multi-mip Bloom pass (Jimenez 13-tap Karis prefilter + downsample + 3x3 tent
// additive upsample). Zero passes and zero transient images are created when disabled.
class BloomPass {
public:
    BloomPass() = default;
    ~BloomPass() = default;

    BloomPass(const BloomPass&) = delete;
    BloomPass& operator=(const BloomPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);

    [[nodiscard]] BloomOutput render(RenderContext& ctx, const BloomInput& input) const;

    [[nodiscard]] std::expected<BloomPassOutputs, core::Error>
    addToGraph(RenderGraph& graph, BloomInputs inputs, const BloomSettings& settings) const;

    void release() noexcept;

    [[nodiscard]] static std::uint32_t
    computeMipCount(rhi::Extent2D hdrExtent, std::uint32_t requestedMips) noexcept;

private:
    FullscreenProgram<gpu::RenderBloomPushParams> m_prefilter{};
    FullscreenProgram<gpu::RenderBloomPushParams> m_downsample{};
    FullscreenProgram<gpu::RenderBloomPushParams> m_upsample{};
    std::uint64_t m_bindingEpoch = 0u;
    std::uint32_t m_linearSampler = 0u;
};

} // namespace ar::render
